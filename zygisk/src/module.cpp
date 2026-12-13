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
// The pre phase:
//   1. checks a readable mapped-package snapshot before touching the companion;
//   2. asks the root companion to re-check apps.conf authoritatively; and
//   3. passes the companion one end of a private control socket.
//
// The post phase writes a single "ready" byte on that socket. The root
// companion then opens /proc/<pid>/ns/mnt for the same process and asks the
// daemon to apply the space's mounts.conf inside that exact final namespace.
// The app blocks until the apply has completed, so no app code can run before
// its mounts are visible.
#include <android/log.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <jni.h>
#include <poll.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <string>

#include "nsmount_config.h"
#include "nsmount_ipc.h"
#include "zygisk.hpp"

namespace {

constexpr const char* kLogTag = "NSMount";
constexpr const char* kMappedPackagesFile = "mapped_packages.conf";
constexpr size_t kMaxSnapshotBytes = 1024 * 1024;
constexpr int kPostSignalTimeoutMs = 60000;
constexpr int kApplyReplyTimeoutMs = 30000;
constexpr uint32_t kMaxApplyDetailBytes = 65536;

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

// Reads and validates one mapped-package snapshot source. The snapshot is a
// fast negative filter only; the root daemon still re-reads apps.conf before
// authorizing any mount work.
bool ReadSnapshot(int fd, const std::string& source, std::string& text) {
    struct stat st {};
    if (fstat(fd, &st) != 0) {
        Log(ANDROID_LOG_WARN, "mapped-package snapshot fstat failed for " + source +
                                  ": " + strerror(errno));
        return false;
    }
    if (!S_ISREG(st.st_mode)) {
        Log(ANDROID_LOG_WARN, "mapped-package snapshot is not a regular file: " + source);
        return false;
    }

    text.clear();
    char buffer[4096];
    while (true) {
        const ssize_t count = read(fd, buffer, sizeof(buffer));
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) {
            Log(ANDROID_LOG_WARN, "read mapped-package snapshot failed for " + source +
                                      ": " + strerror(errno));
            return false;
        }
        if (count == 0) break;
        if (text.size() + static_cast<size_t>(count) > kMaxSnapshotBytes) {
            Log(ANDROID_LOG_WARN, "mapped-package snapshot is too large: " + source);
            return false;
        }
        text.append(buffer, static_cast<size_t>(count));
    }
    return true;
}

bool SnapshotContainsPackage(const std::string& text, const std::string& package) {
    size_t offset = 0;
    while (offset <= text.size()) {
        const size_t newline = text.find('\n', offset);
        const size_t end = newline == std::string::npos ? text.size() : newline;
        size_t begin = offset;
        size_t line_end = end;
        while (begin < line_end &&
               isspace(static_cast<unsigned char>(text[begin]))) {
            ++begin;
        }
        while (line_end > begin &&
               isspace(static_cast<unsigned char>(text[line_end - 1]))) {
            --line_end;
        }
        if (begin < line_end && text[begin] != '#') {
            size_t token_end = begin;
            while (token_end < line_end &&
                   !isspace(static_cast<unsigned char>(text[token_end]))) {
                ++token_end;
            }
            if (text.compare(begin, token_end - begin, package) == 0 &&
                token_end - begin == package.size()) {
                return true;
            }
        }
        if (newline == std::string::npos) break;
        offset = newline + 1;
    }
    return false;
}

bool PackageInSnapshotSource(int fd, const std::string& source,
                             const std::string& package) {
    std::string text;
    if (!ReadSnapshot(fd, source, text)) return false;
    if (!SnapshotContainsPackage(text, package)) return false;
    Log(ANDROID_LOG_INFO, "mapped-package snapshot hit package=" + package +
                              " source=" + source);
    return true;
}

// The module directory is readable by zygote during preAppSpecialize, which is
// why Api::getModuleDir is preferred. Some Zygisk implementations do not expose
// getModuleDir() or reject access through its directory descriptor, so also try
// the known absolute snapshot locations. A readable source that contains the
// package is enough to continue to the authoritative daemon check.
bool PackageInMappedSnapshot(zygisk::Api* api, const std::string& package) {
    bool read_any_source = false;
    if (api != nullptr) {
        const int dir_fd = api->getModuleDir();
        if (dir_fd >= 0) {
            const int fd = openat(dir_fd, kMappedPackagesFile,
                                  O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
            const int open_errno = errno;
            close(dir_fd);
            if (fd >= 0) {
                read_any_source = true;
                const bool hit = PackageInSnapshotSource(
                    fd, std::string("module-dir/") + kMappedPackagesFile, package);
                close(fd);
                if (hit) return true;
            } else {
                Log(ANDROID_LOG_WARN,
                    std::string("cannot read mapped-package snapshot from module directory: ") +
                        strerror(open_errno));
            }
        } else {
            Log(ANDROID_LOG_WARN,
                "cannot get module directory for mapped-package snapshot");
        }
    }

    static constexpr const char* kFallbackSnapshots[] = {
        "/data/adb/modules/nsmount/mapped_packages.conf",
        "/data/adb/modules_update/nsmount/mapped_packages.conf",
        "/data/adb/nsmount/mapped_packages.conf",
    };
    for (const char* path : kFallbackSnapshots) {
        const int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        const int open_errno = errno;
        if (fd < 0) {
            Log(ANDROID_LOG_WARN, std::string("cannot read mapped-package snapshot ") +
                                      path + ": " + strerror(open_errno));
            continue;
        }
        read_any_source = true;
        const bool hit = PackageInSnapshotSource(fd, path, package);
        close(fd);
        if (hit) return true;
    }

    Log(ANDROID_LOG_INFO, "mapped-package snapshot miss package=" + package +
                              (read_any_source ? " (source readable)" : " (no readable source)"));
    return false;
}

bool WriteControlReply(int fd, bool ok, const std::string& detail) {
    std::string message;
    std::string trimmed = detail;
    if (trimmed.size() > kMaxApplyDetailBytes) trimmed.resize(kMaxApplyDetailBytes);
    const uint32_t status = ok ? 0u : 1u;
    const uint32_t length = static_cast<uint32_t>(trimmed.size());
    message.append(reinterpret_cast<const char*>(&status), sizeof(status));
    message.append(reinterpret_cast<const char*>(&length), sizeof(length));
    message.append(trimmed);
    std::string error;
    return nsmount::WriteExact(fd, message.data(), message.size(), error);
}

bool ReadControlReply(int fd, bool& ok, std::string& detail) {
    uint32_t status = 1;
    uint32_t length = 0;
    std::string error;
    if (!nsmount::ReadExact(fd, &status, sizeof(status), error) ||
        !nsmount::ReadExact(fd, &length, sizeof(length), error)) {
        Log(ANDROID_LOG_WARN, "cannot read mount-apply result: " + error);
        return false;
    }
    if (length > kMaxApplyDetailBytes) {
        Log(ANDROID_LOG_WARN, "mount-apply result is oversized");
        return false;
    }
    detail.assign(length, '\0');
    if (length > 0 && !nsmount::ReadExact(fd, detail.data(), detail.size(), error)) {
        Log(ANDROID_LOG_WARN, "cannot read mount-apply detail: " + error);
        return false;
    }
    ok = status == 0;
    return true;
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

        // Do not even connect the root companion for packages that are not in
        // the mapping snapshot. This keeps unmapped processes free of NSMount
        // IPC, namespace, and mount activity.
        if (!PackageInMappedSnapshot(api_, package)) {
            return;
        }

        int control[2] = {-1, -1};
        if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, control) != 0) {
            Log(ANDROID_LOG_WARN, std::string("cannot create post-specialize control socket: ") +
                                      strerror(errno));
            return;
        }
        if (!api_->exemptFd(control[0])) {
            Log(ANDROID_LOG_WARN, "cannot exempt post-specialize control FD");
            close(control[0]);
            close(control[1]);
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
            close(control[0]);
            close(control[1]);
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

        // Give the companion the process-side end of the control socket. The
        // companion holds it across specialization and later uses it to tell
        // this exact process when the final-namespace apply has finished.
        const bool sent = nsmount::SendRequestWithFd(companion, request, control[1], error);
        close(control[1]);
        if (!sent) {
            Log(ANDROID_LOG_WARN, "cannot request mapping for " + package + ": " + error);
            close(control[0]);
            close(companion);
            return;
        }

        nsmount::IpcStatus status = nsmount::IpcStatus::kError;
        std::string returned_space;
        int unexpected_fd = -1;
        if (!nsmount::ReceiveResponseWithFd(companion, status, returned_space, unexpected_fd,
                                            error)) {
            Log(ANDROID_LOG_WARN, "mapping response failed for " + package + ": " + error);
            if (unexpected_fd >= 0) close(unexpected_fd);
            close(control[0]);
            close(companion);
            return;
        }
        close(companion);
        if (unexpected_fd >= 0) close(unexpected_fd);

        if (status == nsmount::IpcStatus::kNotFound) {
            Log(ANDROID_LOG_INFO, "package is not mapped: " + package);
            close(control[0]);
            return;
        }
        if (status != nsmount::IpcStatus::kOk || returned_space.empty()) {
            Log(ANDROID_LOG_WARN, "mapping request rejected for " + package +
                                      " status=" + std::to_string(static_cast<int>(status)));
            close(control[0]);
            return;
        }

        control_fd_ = control[0];
        active_package_ = package;
        active_space_ = returned_space;
        Log(ANDROID_LOG_INFO, "prepared space " + active_space_ + " for " + package);
    }

    void postAppSpecialize([[maybe_unused]] const zygisk::AppSpecializeArgs* args) override {
        if (control_fd_ < 0) return;

        const int control_fd = control_fd_;
        control_fd_ = -1;
        const std::string package = active_package_;
        const std::string space = active_space_;
        active_package_.clear();
        active_space_.clear();

        const char ready = 1;
        std::string error;
        if (!nsmount::WriteExact(control_fd, &ready, sizeof(ready), error)) {
            Log(ANDROID_LOG_WARN, "cannot signal post-specialize readiness for " + package +
                                      ": " + error);
            close(control_fd);
            return;
        }

        struct pollfd pfd {};
        pfd.fd = control_fd;
        pfd.events = POLLIN | POLLHUP | POLLERR;
        int ready_count = 0;
        do {
            ready_count = poll(&pfd, 1, kApplyReplyTimeoutMs);
        } while (ready_count < 0 && errno == EINTR);
        if (ready_count <= 0) {
            Log(ANDROID_LOG_WARN, "timed out waiting for mount application for " + package);
            close(control_fd);
            return;
        }

        bool ok = false;
        std::string detail;
        if (!ReadControlReply(control_fd, ok, detail)) {
            close(control_fd);
            return;
        }
        close(control_fd);
        if (ok) {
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
    int control_fd_ = -1;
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

void SendControlResult(int control_fd, bool ok, const std::string& detail) {
    if (control_fd < 0) return;
    if (!WriteControlReply(control_fd, ok, detail)) {
        Log(ANDROID_LOG_WARN, "cannot send mount-apply result to app");
    }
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
    int control_fd = -1;
    if (!nsmount::ReceiveRequestWithFd(client, request, control_fd, error)) {
        SendErrorResponse(client, nsmount::IpcStatus::kBadRequest);
        if (control_fd >= 0) close(control_fd);
        close(client);
        return;
    }
    if (request.type != nsmount::RequestType::kResolveMapping ||
        !nsmount::IsValidPackageName(request.package_name) || control_fd < 0) {
        Log(ANDROID_LOG_WARN, "companion received bad mapping request");
        SendErrorResponse(client, nsmount::IpcStatus::kBadRequest);
        if (control_fd >= 0) close(control_fd);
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
        close(control_fd);
        close(client);
        return;
    }
    if (!nsmount::SendRequest(daemon, request, error)) {
        Log(ANDROID_LOG_ERROR, "companion cannot send resolve request: " + error);
        SendErrorResponse(client, nsmount::IpcStatus::kError);
        close(control_fd);
        close(daemon);
        close(client);
        return;
    }

    nsmount::IpcStatus status = nsmount::IpcStatus::kError;
    std::string space;
    int unexpected_fd = -1;
    if (!nsmount::ReceiveResponseWithFd(daemon, status, space, unexpected_fd, error)) {
        Log(ANDROID_LOG_ERROR, "companion resolve response failed: " + error);
        SendErrorResponse(client, nsmount::IpcStatus::kError);
        if (unexpected_fd >= 0) close(unexpected_fd);
        close(control_fd);
        close(daemon);
        close(client);
        return;
    }
    close(daemon);
    if (unexpected_fd >= 0) close(unexpected_fd);

    if (status != nsmount::IpcStatus::kOk) {
        Log(ANDROID_LOG_WARN, "daemon rejected package " + request.package_name +
                                  " status=" + std::to_string(static_cast<int>(status)));
    } else {
        Log(ANDROID_LOG_INFO, "daemon resolved space " + space + " for " +
                                  request.package_name);
    }
    std::string send_error;
    if (!nsmount::SendResponseWithFd(client, nsmount::EncodeResponse(status, space), -1,
                                     send_error)) {
        Log(ANDROID_LOG_WARN, "companion cannot return resolve response: " + send_error);
        close(control_fd);
        close(client);
        return;
    }
    close(client);
    if (status != nsmount::IpcStatus::kOk) {
        close(control_fd);
        return;
    }

    // The pre-specialization response has been delivered. Wait until the same
    // process reaches postAppSpecialize, at which point /proc/<pid>/ns/mnt is
    // the final Android app mount namespace rather than the pre-app view.
    struct pollfd pfd {};
    pfd.fd = control_fd;
    pfd.events = POLLIN | POLLHUP | POLLERR;
    int ready_count = 0;
    do {
        ready_count = poll(&pfd, 1, kPostSignalTimeoutMs);
    } while (ready_count < 0 && errno == EINTR);
    if (ready_count <= 0) {
        SendControlResult(control_fd, false, "timed out waiting for postAppSpecialize");
        close(control_fd);
        return;
    }
    char ready = 0;
    if (!nsmount::ReadExact(control_fd, &ready, sizeof(ready), error) || ready != 1) {
        SendControlResult(control_fd, false, "invalid post-specialize readiness signal");
        close(control_fd);
        return;
    }

    const std::string namespace_path =
        "/proc/" + std::to_string(request.pid) + "/ns/mnt";
    const int final_namespace = open(namespace_path.c_str(), O_RDONLY | O_CLOEXEC);
    if (final_namespace < 0) {
        const std::string detail = "cannot open final app mount namespace: " +
                                   std::string(strerror(errno));
        Log(ANDROID_LOG_ERROR, detail);
        SendControlResult(control_fd, false, detail);
        close(control_fd);
        return;
    }

    nsmount::Request apply_request = request;
    apply_request.type = nsmount::RequestType::kApplyNamespace;
    const int apply_daemon = ConnectAbstractSocket(nsmount::kDefaultSocketName);
    if (apply_daemon < 0) {
        const std::string detail = "cannot connect daemon for mount apply: " +
                                   std::string(strerror(errno));
        Log(ANDROID_LOG_ERROR, detail);
        SendControlResult(control_fd, false, detail);
        close(final_namespace);
        close(control_fd);
        return;
    }
    if (!nsmount::SendRequestWithFd(apply_daemon, apply_request, final_namespace, error)) {
        const std::string detail = "cannot send mount-apply request: " + error;
        Log(ANDROID_LOG_ERROR, detail);
        SendControlResult(control_fd, false, detail);
        close(apply_daemon);
        close(final_namespace);
        close(control_fd);
        return;
    }
    close(final_namespace);

    nsmount::IpcStatus apply_status = nsmount::IpcStatus::kError;
    std::string applied_space;
    int reply_fd = -1;
    if (!nsmount::ReceiveResponseWithFd(apply_daemon, apply_status, applied_space, reply_fd,
                                        error)) {
        const std::string detail = "mount-apply response failed: " + error;
        Log(ANDROID_LOG_ERROR, detail);
        SendControlResult(control_fd, false, detail);
        if (reply_fd >= 0) close(reply_fd);
        close(apply_daemon);
        close(control_fd);
        return;
    }
    close(apply_daemon);
    if (reply_fd >= 0) close(reply_fd);

    const bool ok = apply_status == nsmount::IpcStatus::kOk;
    if (ok) {
        Log(ANDROID_LOG_INFO, "daemon applied space " + applied_space + " to " +
                                  request.package_name + " final namespace");
        SendControlResult(control_fd, true, "");
    } else {
        const std::string detail =
            "daemon mount apply failed with status " +
            std::to_string(static_cast<int>(apply_status));
        Log(ANDROID_LOG_ERROR, detail);
        SendControlResult(control_fd, false, detail);
    }
    close(control_fd);
}

}  // namespace

REGISTER_ZYGISK_MODULE(NSMountModule)
REGISTER_ZYGISK_COMPANION(CompanionHandler)
