// SPDX-License-Identifier: Apache-2.0
//
// NSMount Zygisk entry point.
//
// Package authorization is checked before app specialization, but the actual
// mount application is deliberately delayed until postAppSpecialize. Android
// creates the final app-specific mount namespace (including the /data/user
// tmpfs and per-app data bind mounts) after preAppSpecialize, so mounts created
// earlier are hidden by that later Android mount work.
//
// The pre phase asks the root companion and daemon to check apps.conf
// authoritatively. The companion returns a small anonymous shared-memory page
// along with the resolve response; the app maps it immediately and closes the
// FD, so no FD needs to survive zygote specialization. The companion relabels
// the memfd as zygote_tmpfs before sending it, because the app receives it
// while still in the zygote SELinux domain and cannot receive a tmpfs-labeled
// FD.
//
// The post phase sets a release flag in that shared page. The root companion
// sees it, opens /proc/<pid>/ns/mnt for the same process, and asks the daemon
// to apply the space's mounts.conf inside that exact final namespace. The app
// blocks on an acquire flag until the apply has completed, so no app code can
// run before its mounts are visible.
#include <android/log.h>
#include <errno.h>
#include <fcntl.h>
#include <jni.h>
#include <sched.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

#include <string>
#include <vector>

#include "nsmount_config.h"
#include "nsmount_ipc.h"
#include "zygisk.hpp"

#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif

namespace {

constexpr const char* kLogTag = "NSMount";
constexpr int kPostSignalTimeoutMs = 60000;
constexpr int kApplyReplyTimeoutMs = 30000;
constexpr uint32_t kMaxApplyDetailBytes = 65536;
constexpr uint32_t kControlMagic = 0x4e534d43u;  // "NSMC"
constexpr uint32_t kControlVersion = 2u;
constexpr long kControlPollIntervalNs = 2L * 1000L * 1000L;
constexpr const char* kZygoteTmpfsSelinuxContext = "u:object_r:zygote_tmpfs:s0";

// One page-shared control block per mapped app process. The app and companion
// only use atomic flag operations for synchronization; the detail buffer is
// published before apply_done is released and read only after it is acquired.
struct SharedControl {
    uint32_t magic;
    uint32_t version;
    uint32_t post_ready;   // app writes 1, companion waits
    uint32_t apply_done;   // companion writes 1, app waits
    uint32_t pre_abort;    // app writes 1 if entering S failed
    int32_t status;        // 0 = ok, 1 = error
    uint32_t detail_length;
    char detail[kMaxApplyDetailBytes];
};

void Log(int priority, const std::string& message) {
    __android_log_write(priority, kLogTag, message.c_str());
}

std::string JStringToUtf8(JNIEnv* env, jstring value) {
    if (env == nullptr || value == nullptr) return {};
    const char* chars = env->GetStringUTFChars(value, nullptr);
    if (chars == nullptr) return {};
    std::string result(chars);
    env->ReleaseStringUTFChars(value, chars);
    return result;
}

bool PackageFromDataDir(const std::string& path, std::string& package) {
    size_t end = path.size();
    while (end > 0 && path[end - 1] == '/') --end;
    if (end == 0) return false;
    const size_t slash = path.rfind('/', end - 1);
    if (slash == std::string::npos || slash + 1 >= end) return false;
    package = path.substr(slash + 1, end - slash - 1);
    return nsmount::IsValidPackageName(package);
}

std::string PackageFromNiceName(std::string name) {
    const size_t colon = name.find(':');
    if (colon != std::string::npos) name.resize(colon);
    return name;
}

int ConnectAbstractSocket(const std::string& name) {
    if (name.empty() ||
        name.size() + 1 > sizeof(((struct sockaddr_un*)nullptr)->sun_path)) {
        return -1;
    }
    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct sockaddr_un address {};
    address.sun_family = AF_UNIX;
    address.sun_path[0] = '\0';
    memcpy(address.sun_path + 1, name.data(), name.size());
    const socklen_t length = static_cast<socklen_t>(
        offsetof(struct sockaddr_un, sun_path) + 1 + name.size());
    if (connect(fd, reinterpret_cast<const struct sockaddr*>(&address), length) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

bool SendErrorResponse(int socket_fd, nsmount::IpcStatus status) {
    std::string error;
    return nsmount::SendResponseWithFd(
        socket_fd, nsmount::EncodeResponse(status, ""), -1, error);
}

bool WaitForSharedFlag(const uint32_t* flag, uint32_t expected, int timeout_ms) {
    struct timespec start {};
    if (clock_gettime(CLOCK_MONOTONIC, &start) != 0) {
        Log(ANDROID_LOG_WARN, std::string("clock_gettime failed: ") + strerror(errno));
        return false;
    }
    const struct timespec pause {0, kControlPollIntervalNs};
    for (;;) {
        if (__atomic_load_n(flag, __ATOMIC_ACQUIRE) == expected) return true;
        struct timespec now {};
        if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
            Log(ANDROID_LOG_WARN, std::string("clock_gettime failed: ") + strerror(errno));
            return false;
        }
        const int64_t elapsed_ms =
            (static_cast<int64_t>(now.tv_sec) - static_cast<int64_t>(start.tv_sec)) * 1000 +
            (static_cast<int64_t>(now.tv_nsec) - static_cast<int64_t>(start.tv_nsec)) /
                1000000;
        if (elapsed_ms >= timeout_ms) return false;
        nanosleep(&pause, nullptr);
    }
}

void CloseFds(std::vector<int>& fds) {
    for (int fd : fds) {
        if (fd >= 0) close(fd);
    }
    fds.clear();
}

// Returns 1 when the first flag is set, 2 when the second flag is set, and 0
// on timeout.
int WaitForAnySharedFlag(const uint32_t* first, const uint32_t* second, int timeout_ms) {
    struct timespec start {};
    if (clock_gettime(CLOCK_MONOTONIC, &start) != 0) {
        Log(ANDROID_LOG_WARN, std::string("clock_gettime failed: ") + strerror(errno));
        return 0;
    }
    const struct timespec pause {0, kControlPollIntervalNs};
    for (;;) {
        if (__atomic_load_n(first, __ATOMIC_ACQUIRE) == 1u) return 1;
        if (__atomic_load_n(second, __ATOMIC_ACQUIRE) == 1u) return 2;
        struct timespec now {};
        if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
            Log(ANDROID_LOG_WARN, std::string("clock_gettime failed: ") + strerror(errno));
            return 0;
        }
        const int64_t elapsed_ms =
            (static_cast<int64_t>(now.tv_sec) - static_cast<int64_t>(start.tv_sec)) * 1000 +
            (static_cast<int64_t>(now.tv_nsec) - static_cast<int64_t>(start.tv_nsec)) /
                1000000;
        if (elapsed_ms >= timeout_ms) return 0;
        nanosleep(&pause, nullptr);
    }
}

bool CreateSharedControl(int& out_fd, SharedControl** out_block, std::string& error) {
    out_fd = -1;
    *out_block = nullptr;
    const int fd = memfd_create("nsmount-control", MFD_CLOEXEC);
    if (fd < 0) {
        error = std::string("memfd_create failed: ") + strerror(errno);
        return false;
    }
    if (ftruncate(fd, static_cast<off_t>(sizeof(SharedControl))) != 0) {
        error = std::string("ftruncate failed: ") + strerror(errno);
        close(fd);
        return false;
    }
    void* mapping = mmap(nullptr, sizeof(SharedControl), PROT_READ | PROT_WRITE,
                         MAP_SHARED, fd, 0);
    if (mapping == MAP_FAILED) {
        error = std::string("mmap failed: ") + strerror(errno);
        close(fd);
        return false;
    }
    auto* block = static_cast<SharedControl*>(mapping);
    memset(block, 0, sizeof(SharedControl));
    __atomic_store_n(&block->magic, kControlMagic, __ATOMIC_RELAXED);
    __atomic_store_n(&block->version, kControlVersion, __ATOMIC_RELAXED);
    __atomic_store_n(&block->post_ready, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&block->apply_done, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&block->pre_abort, 0u, __ATOMIC_RELAXED);
    out_fd = fd;
    *out_block = block;
    return true;
}

bool RelabelSharedControlForZygote(int fd, std::string& error) {
    const size_t context_length = strlen(kZygoteTmpfsSelinuxContext);
    if (fsetxattr(fd, "security.selinux", kZygoteTmpfsSelinuxContext,
                  context_length, 0) != 0) {
        error = std::string("fsetxattr security.selinux failed: ") + strerror(errno);
        return false;
    }
    return true;
}

void PublishControlResult(SharedControl* block, bool ok, const std::string& detail) {
    if (block == nullptr) return;
    size_t length = detail.size();
    if (length > kMaxApplyDetailBytes) length = kMaxApplyDetailBytes;
    if (length > 0) memcpy(block->detail, detail.data(), length);
    __atomic_store_n(&block->detail_length, static_cast<uint32_t>(length),
                     __ATOMIC_RELAXED);
    __atomic_store_n(&block->status, static_cast<int32_t>(ok ? 0 : 1),
                     __ATOMIC_RELAXED);
    __atomic_store_n(&block->apply_done, 1u, __ATOMIC_RELEASE);
}

void PublishPreAbort(SharedControl* block, const std::string& detail) {
    if (block == nullptr) return;
    size_t length = detail.size();
    if (length > kMaxApplyDetailBytes) length = kMaxApplyDetailBytes;
    if (length > 0) memcpy(block->detail, detail.data(), length);
    __atomic_store_n(&block->detail_length, static_cast<uint32_t>(length),
                     __ATOMIC_RELAXED);
    __atomic_store_n(&block->status, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&block->pre_abort, 1u, __ATOMIC_RELEASE);
}

class NSMountModule final : public zygisk::ModuleBase {
public:
    void onLoad(zygisk::Api* api, JNIEnv* env) override {
        api_ = api;
        env_ = env;
    }

    void preAppSpecialize(zygisk::AppSpecializeArgs* args) override {
        if (api_ == nullptr || args == nullptr) return;

        // NSMount installs no hooks. Ask Zygisk to unmap this library after
        // specialization so it does not remain resident in the target process.
        api_->setOption(zygisk::Option::DLCLOSE_MODULE_LIBRARY);

        const int32_t uid = static_cast<int32_t>(args->uid);
        if (uid <= 0) return;
        const int32_t app_id = uid % 100000;
        if (app_id < 10000 || app_id > 19999) return;

        std::string package;
        const std::string data_dir = env_ == nullptr ? std::string()
                                                     : JStringToUtf8(env_, args->app_data_dir);
        if (!PackageFromDataDir(data_dir, package) && env_ != nullptr) {
            const std::string nice_name = JStringToUtf8(env_, args->nice_name);
            const std::string candidate = PackageFromNiceName(nice_name);
            if (nsmount::IsValidPackageName(candidate)) package = candidate;
        }
        if (package.empty()) {
            Log(ANDROID_LOG_WARN, "cannot determine package name for uid " +
                                      std::to_string(uid));
            return;
        }

        Log(ANDROID_LOG_INFO, "preAppSpecialize uid=" + std::to_string(uid) +
                                  " pid=" + std::to_string(getpid()) +
                                  " package=" + package +
                                  " data_dir=" + data_dir);
        const int companion = api_->connectCompanion();
        if (companion < 0) {
            Log(ANDROID_LOG_WARN, "cannot connect companion for " + package +
                                      ": " + strerror(errno));
            return;
        }

        std::string error;
        nsmount::Request request;
        request.type = nsmount::RequestType::kResolveMapping;
        request.uid = uid;
        request.pid = static_cast<int32_t>(getpid());
        request.gid = static_cast<int32_t>(args->gid);
        request.package_name = package;
        request.app_data_dir = data_dir;

        if (!nsmount::SendRequest(companion, request, error)) {
            Log(ANDROID_LOG_WARN, "cannot request mapping for " + package + ": " + error);
            close(companion);
            return;
        }

        nsmount::IpcStatus status = nsmount::IpcStatus::kError;
        std::string returned_space;
        std::vector<int> response_fds;
        if (!nsmount::ReceiveResponseWithFds(companion, status, returned_space,
                                             response_fds, error)) {
            Log(ANDROID_LOG_WARN, "mapping response failed for " + package + ": " + error);
            CloseFds(response_fds);
            close(companion);
            return;
        }
        close(companion);

        if (status == nsmount::IpcStatus::kNotFound) {
            Log(ANDROID_LOG_INFO, "package is not mapped: " + package);
            CloseFds(response_fds);
            return;
        }
        if (status != nsmount::IpcStatus::kOk || returned_space.empty()) {
            Log(ANDROID_LOG_WARN, "mapping request rejected for " + package +
                                      " status=" + std::to_string(static_cast<int>(status)));
            CloseFds(response_fds);
            return;
        }
        if (response_fds.size() != 2) {
            Log(ANDROID_LOG_WARN, "mapping response missing space/control FDs for " +
                                      package);
            CloseFds(response_fds);
            return;
        }

        const int space_fd = response_fds[0];
        const int shared_fd = response_fds[1];
        void* mapping = mmap(nullptr, sizeof(SharedControl), PROT_READ | PROT_WRITE,
                             MAP_SHARED, shared_fd, 0);
        if (mapping == MAP_FAILED) {
            const std::string mmap_error = strerror(errno);
            close(space_fd);
            close(shared_fd);
            Log(ANDROID_LOG_WARN, "cannot mmap shared control for " + package + ": " +
                                      mmap_error);
            return;
        }
        close(shared_fd);

        auto* block = static_cast<SharedControl*>(mapping);
        const uint32_t magic = __atomic_load_n(&block->magic, __ATOMIC_ACQUIRE);
        const uint32_t version = __atomic_load_n(&block->version, __ATOMIC_ACQUIRE);
        if (magic != kControlMagic || version != kControlVersion) {
            close(space_fd);
            munmap(block, sizeof(SharedControl));
            Log(ANDROID_LOG_WARN, "invalid shared control header for " + package);
            return;
        }

        std::string namespace_error;
        if (setns(space_fd, CLONE_NEWNS) != 0) {
            namespace_error = std::string("setns space namespace: ") + strerror(errno);
        } else if (unshare(CLONE_NEWNS) != 0) {
            namespace_error = std::string("unshare app mount namespace: ") + strerror(errno);
        } else if (mount(nullptr, "/", nullptr, MS_REC | MS_SLAVE, nullptr) != 0) {
            namespace_error = std::string("make app namespace slave of space: ") +
                              strerror(errno);
        }
        close(space_fd);
        response_fds.clear();
        if (!namespace_error.empty()) {
            PublishPreAbort(block, namespace_error);
            munmap(block, sizeof(SharedControl));
            Log(ANDROID_LOG_WARN, "cannot enter space " + returned_space + " for " +
                                      package + ": " + namespace_error);
            return;
        }

        control_block_ = block;
        active_package_ = package;
        active_space_ = returned_space;
        Log(ANDROID_LOG_INFO, "prepared space " + active_space_ + " for " + package);
    }

    void postAppSpecialize([[maybe_unused]] const zygisk::AppSpecializeArgs* args) override {
        SharedControl* block = control_block_;
        control_block_ = nullptr;
        if (block == nullptr) return;

        const std::string package = active_package_;
        const std::string space = active_space_;
        active_package_.clear();
        active_space_.clear();

        __atomic_store_n(&block->post_ready, 1u, __ATOMIC_RELEASE);
        if (!WaitForSharedFlag(&block->apply_done, 1u, kApplyReplyTimeoutMs)) {
            Log(ANDROID_LOG_WARN, "timed out waiting for mount application for " + package);
            munmap(block, sizeof(SharedControl));
            return;
        }

        const int32_t result_status = __atomic_load_n(&block->status, __ATOMIC_ACQUIRE);
        const uint32_t detail_length =
            __atomic_load_n(&block->detail_length, __ATOMIC_ACQUIRE);
        if (detail_length > kMaxApplyDetailBytes) {
            Log(ANDROID_LOG_WARN, "mount application result is oversized for " + package);
            munmap(block, sizeof(SharedControl));
            return;
        }
        std::string detail;
        if (detail_length > 0) detail.assign(block->detail, detail_length);
        munmap(block, sizeof(SharedControl));

        if (result_status == 0) {
            Log(ANDROID_LOG_INFO, "applied space " + space + " to final namespace for " +
                                      package);
        } else {
            Log(ANDROID_LOG_ERROR, "mount application failed for " + package + ": " +
                                       (detail.empty() ? "unknown error" : detail));
        }
    }

private:
    zygisk::Api* api_ = nullptr;
    JNIEnv* env_ = nullptr;
    SharedControl* control_block_ = nullptr;
    std::string active_package_;
    std::string active_space_;
};

bool PeerLooksLikeZygoteOrApp(int socket_fd) {
    struct ucred credentials {};
    socklen_t length = sizeof(credentials);
    if (getsockopt(socket_fd, SOL_SOCKET, SO_PEERCRED, &credentials, &length) != 0 ||
        length != sizeof(credentials)) {
        return false;
    }
    if (credentials.uid == 0) return true;
    const uint32_t app_id = credentials.uid % 100000u;
    return app_id >= 10000u && app_id <= 19999u;
}

void CompanionHandler(int client) {
    if (!PeerLooksLikeZygoteOrApp(client)) {
        Log(ANDROID_LOG_WARN, "companion rejected unauthorized peer");
        SendErrorResponse(client, nsmount::IpcStatus::kUnauthorized);
        close(client);
        return;
    }

    nsmount::Request request;
    std::string error;
    int unexpected_request_fd = -1;
    if (!nsmount::ReceiveRequestWithFd(client, request, unexpected_request_fd, error)) {
        SendErrorResponse(client, nsmount::IpcStatus::kBadRequest);
        if (unexpected_request_fd >= 0) close(unexpected_request_fd);
        close(client);
        return;
    }
    if (request.type != nsmount::RequestType::kResolveMapping ||
        !nsmount::IsValidPackageName(request.package_name)) {
        Log(ANDROID_LOG_WARN, "companion received bad mapping request");
        SendErrorResponse(client, nsmount::IpcStatus::kBadRequest);
        if (unexpected_request_fd >= 0) close(unexpected_request_fd);
        close(client);
        return;
    }
    if (unexpected_request_fd >= 0) {
        Log(ANDROID_LOG_WARN, "companion rejected unexpected FD in mapping request");
        close(unexpected_request_fd);
        SendErrorResponse(client, nsmount::IpcStatus::kBadRequest);
        close(client);
        return;
    }

    Log(ANDROID_LOG_INFO, "companion resolving uid=" +
                              std::to_string(request.uid) + " pid=" +
                              std::to_string(request.pid) + " package=" +
                              request.package_name);
    const int daemon = ConnectAbstractSocket(nsmount::kDefaultSocketName);
    if (daemon < 0) {
        Log(ANDROID_LOG_ERROR, "companion cannot connect daemon: " +
                                   std::string(strerror(errno)));
        SendErrorResponse(client, nsmount::IpcStatus::kError);
        close(client);
        return;
    }
    if (!nsmount::SendRequest(daemon, request, error)) {
        Log(ANDROID_LOG_ERROR, "companion cannot send resolve request: " + error);
        SendErrorResponse(client, nsmount::IpcStatus::kError);
        close(daemon);
        close(client);
        return;
    }

    nsmount::IpcStatus status = nsmount::IpcStatus::kError;
    std::string space;
    std::vector<int> daemon_fds;
    if (!nsmount::ReceiveResponseWithFds(daemon, status, space, daemon_fds, error)) {
        Log(ANDROID_LOG_ERROR, "companion resolve response failed: " + error);
        SendErrorResponse(client, nsmount::IpcStatus::kError);
        CloseFds(daemon_fds);
        close(daemon);
        close(client);
        return;
    }
    close(daemon);

    if (status != nsmount::IpcStatus::kOk || space.empty()) {
        Log(ANDROID_LOG_WARN, "daemon rejected package " + request.package_name +
                                  " status=" + std::to_string(static_cast<int>(status)));
        CloseFds(daemon_fds);
        std::string send_error;
        if (!nsmount::SendResponseWithFd(client, nsmount::EncodeResponse(status, space), -1,
                                         send_error)) {
            Log(ANDROID_LOG_WARN, "companion cannot return resolve response: " + send_error);
        }
        close(client);
        return;
    }
    if (daemon_fds.size() != 1) {
        Log(ANDROID_LOG_ERROR, "daemon resolve response has no space namespace FD for " +
                                   request.package_name);
        CloseFds(daemon_fds);
        SendErrorResponse(client, nsmount::IpcStatus::kError);
        close(client);
        return;
    }
    const int space_fd = daemon_fds[0];

    Log(ANDROID_LOG_INFO, "daemon resolved space " + space + " for " +
                              request.package_name);
    int shared_fd = -1;
    SharedControl* block = nullptr;
    std::string shared_error;
    if (!CreateSharedControl(shared_fd, &block, shared_error)) {
        Log(ANDROID_LOG_ERROR, "companion cannot create shared control for " +
                                   request.package_name + ": " + shared_error);
        close(space_fd);
        SendErrorResponse(client, nsmount::IpcStatus::kError);
        close(client);
        return;
    }

    if (!RelabelSharedControlForZygote(shared_fd, shared_error)) {
        Log(ANDROID_LOG_ERROR, "companion cannot relabel shared control for " +
                                   request.package_name + ": " + shared_error);
        CloseFds(daemon_fds);
        close(shared_fd);
        munmap(block, sizeof(SharedControl));
        SendErrorResponse(client, nsmount::IpcStatus::kError);
        close(client);
        return;
    }

    const std::vector<int> app_fds = {space_fd, shared_fd};
    std::string send_error;
    if (!nsmount::SendResponseWithFds(client, nsmount::EncodeResponse(status, space),
                                      app_fds, send_error)) {
        Log(ANDROID_LOG_WARN, "companion cannot return resolve response: " + send_error);
        close(space_fd);
        close(shared_fd);
        munmap(block, sizeof(SharedControl));
        close(client);
        return;
    }
    close(space_fd);
    close(shared_fd);
    close(client);

    // The resolve response, S namespace FD and shared-memory page have been
    // delivered. Wait until the same process reaches postAppSpecialize.
    const int signal = WaitForAnySharedFlag(&block->post_ready, &block->pre_abort,
                                            kPostSignalTimeoutMs);
    if (signal == 2) {
        const uint32_t detail_length =
            __atomic_load_n(&block->detail_length, __ATOMIC_ACQUIRE);
        std::string detail;
        if (detail_length <= kMaxApplyDetailBytes && detail_length > 0) {
            detail.assign(block->detail, detail_length);
        }
        Log(ANDROID_LOG_WARN, "app aborted namespace setup for " +
                                  request.package_name + ": " +
                                  (detail.empty() ? "unknown error" : detail));
        munmap(block, sizeof(SharedControl));
        return;
    }
    if (signal != 1) {
        const std::string detail = "timed out waiting for postAppSpecialize";
        Log(ANDROID_LOG_ERROR, detail + " for " + request.package_name);
        PublishControlResult(block, false, detail);
        munmap(block, sizeof(SharedControl));
        return;
    }

    auto finish = [&](bool ok, const std::string& detail) {
        PublishControlResult(block, ok, detail);
        munmap(block, sizeof(SharedControl));
    };

    const std::string namespace_path =
        "/proc/" + std::to_string(request.pid) + "/ns/mnt";
    const int final_namespace = open(namespace_path.c_str(), O_RDONLY | O_CLOEXEC);
    if (final_namespace < 0) {
        const std::string detail = "cannot open final app mount namespace: " +
                                   std::string(strerror(errno));
        Log(ANDROID_LOG_ERROR, detail);
        finish(false, detail);
        return;
    }

    nsmount::Request apply_request = request;
    apply_request.type = nsmount::RequestType::kApplyNamespace;
    const int apply_daemon = ConnectAbstractSocket(nsmount::kDefaultSocketName);
    if (apply_daemon < 0) {
        const std::string detail = "cannot connect daemon for mount apply: " +
                                   std::string(strerror(errno));
        Log(ANDROID_LOG_ERROR, detail);
        finish(false, detail);
        close(final_namespace);
        return;
    }
    if (!nsmount::SendRequestWithFd(apply_daemon, apply_request, final_namespace, error)) {
        const std::string detail = "cannot send mount-apply request: " + error;
        Log(ANDROID_LOG_ERROR, detail);
        finish(false, detail);
        close(apply_daemon);
        close(final_namespace);
        return;
    }
    close(final_namespace);

    nsmount::IpcStatus apply_status = nsmount::IpcStatus::kError;
    std::string applied_space;
    std::vector<int> reply_fds;
    if (!nsmount::ReceiveResponseWithFds(apply_daemon, apply_status, applied_space,
                                         reply_fds, error)) {
        const std::string detail = "mount-apply response failed: " + error;
        Log(ANDROID_LOG_ERROR, detail);
        finish(false, detail);
        CloseFds(reply_fds);
        close(apply_daemon);
        return;
    }
    close(apply_daemon);
    CloseFds(reply_fds);

    if (apply_status == nsmount::IpcStatus::kOk) {
        Log(ANDROID_LOG_INFO, "daemon applied space " + applied_space + " to " +
                                  request.package_name + " final namespace");
        finish(true, "");
    } else {
        const std::string detail =
            "daemon mount apply failed with status " +
            std::to_string(static_cast<int>(apply_status));
        Log(ANDROID_LOG_ERROR, detail);
        finish(false, detail);
    }
}

}  // namespace

REGISTER_ZYGISK_MODULE(NSMountModule)
REGISTER_ZYGISK_COMPANION(CompanionHandler)
