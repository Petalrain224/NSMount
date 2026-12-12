// SPDX-License-Identifier: Apache-2.0
//
// NSMount Zygisk entry point.
//
// The app process never reads apps.conf: /data/adb/nsmount is root-only, so a
// sandboxed app cannot be the source of truth for its mapping. Every application
// process asks the root companion for a namespace; the companion forwards the
// request to the daemon, which re-reads apps.conf and authorizes every request.
// Unmapped apps receive kNotFound and are left untouched. Mapped apps receive
// the held mount namespace FD and enter it during preAppSpecialize.
#include <android/log.h>
#include <errno.h>
#include <fcntl.h>
#include <jni.h>
#include <sched.h>
#include <stddef.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <string>

#include "nsmount_config.h"
#include "nsmount_ipc.h"
#include "zygisk.hpp"

namespace {

constexpr const char* kLogTag = "NSMount";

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

class NSMountModule final : public zygisk::ModuleBase {
public:
    void onLoad(zygisk::Api* api, JNIEnv* env) override {
        api_ = api;
        env_ = env;
    }

    void preAppSpecialize(zygisk::AppSpecializeArgs* args) override {
        if (api_ == nullptr || args == nullptr) return;

        // NSMount does not install hooks. Let Zygisk unmap this library after
        // specialization so the module leaves no persistent executable mapping
        // behind in the target process.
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
        request.type = nsmount::RequestType::kGetNamespace;
        request.uid = uid;
        request.pid = static_cast<int32_t>(getpid());
        request.gid = static_cast<int32_t>(args->gid);
        request.package_name = package;
        request.app_data_dir = data_dir;

        // Clone the namespace topology that this process currently sees. A
        // daemon-side holder created from the daemon's own namespace can see a
        // different /data/user/0 layout than the app (Android gives each app a
        // private app-data mount tree). Passing this FD lets the holder build
        // the space from the requester's actual view, so configured sources and
        // targets resolve to the same dentries the app will use after setns.
        const int app_mount_ns = open("/proc/self/ns/mnt", O_RDONLY | O_CLOEXEC);
        if (app_mount_ns < 0) {
            Log(ANDROID_LOG_WARN, "cannot open current mount namespace for " + package +
                                      ": " + strerror(errno));
        }
        if (!nsmount::SendRequestWithFd(companion, request, app_mount_ns, error)) {
            if (app_mount_ns >= 0) close(app_mount_ns);
            Log(ANDROID_LOG_WARN, "cannot request namespace for " + package + ": " + error);
            close(companion);
            return;
        }
        if (app_mount_ns >= 0) close(app_mount_ns);

        nsmount::IpcStatus status = nsmount::IpcStatus::kError;
        std::string returned_space;
        int namespace_fd = -1;
        if (!nsmount::ReceiveResponseWithFd(companion, status, returned_space, namespace_fd,
                                            error)) {
            Log(ANDROID_LOG_WARN, "namespace response failed for " + package + ": " + error);
            close(companion);
            return;
        }
        close(companion);

        if (status == nsmount::IpcStatus::kNotFound) {
            if (namespace_fd >= 0) close(namespace_fd);
            Log(ANDROID_LOG_INFO, "package is not mapped: " + package);
            return;
        }
        if (status != nsmount::IpcStatus::kOk || namespace_fd < 0 ||
            returned_space.empty()) {
            if (namespace_fd >= 0) close(namespace_fd);
            Log(ANDROID_LOG_WARN, "namespace request rejected for " + package +
                                      " status=" + std::to_string(static_cast<int>(status)));
            return;
        }
        if (setns(namespace_fd, CLONE_NEWNS) != 0) {
            Log(ANDROID_LOG_ERROR,
                "setns failed for " + package + ": " + strerror(errno));
            close(namespace_fd);
            return;
        }
        close(namespace_fd);
        Log(ANDROID_LOG_INFO, "entered space " + returned_space + " for " + package);
    }

private:
    zygisk::Api* api_ = nullptr;
    JNIEnv* env_ = nullptr;
};

bool PeerLooksLikeZyoteOrApp(int socket_fd) {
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
    if (!PeerLooksLikeZyoteOrApp(client)) {
        Log(ANDROID_LOG_WARN, "companion rejected unauthorized peer");
        SendErrorResponse(client, nsmount::IpcStatus::kUnauthorized);
        close(client);
        return;
    }

    nsmount::Request request;
    std::string error;
    int app_mount_ns = -1;
    if (!nsmount::ReceiveRequestWithFd(client, request, app_mount_ns, error)) {
        SendErrorResponse(client, nsmount::IpcStatus::kBadRequest);
        close(client);
        return;
    }
    if (request.type != nsmount::RequestType::kGetNamespace ||
        !nsmount::IsValidPackageName(request.package_name)) {
        Log(ANDROID_LOG_WARN, "companion received bad namespace request");
        SendErrorResponse(client, nsmount::IpcStatus::kBadRequest);
        if (app_mount_ns >= 0) close(app_mount_ns);
        close(client);
        return;
    }

    Log(ANDROID_LOG_INFO, "companion forwarding request uid=" +
                              std::to_string(request.uid) + " pid=" +
                              std::to_string(request.pid) + " package=" +
                              request.package_name);
    const int daemon = ConnectAbstractSocket(nsmount::kDefaultSocketName);
    if (daemon < 0) {
        Log(ANDROID_LOG_ERROR, "companion cannot connect daemon: " + std::string(strerror(errno)));
        SendErrorResponse(client, nsmount::IpcStatus::kError);
        if (app_mount_ns >= 0) close(app_mount_ns);
        close(client);
        return;
    }
    if (!nsmount::SendRequestWithFd(daemon, request, app_mount_ns, error)) {
        Log(ANDROID_LOG_ERROR, "companion cannot send daemon request: " + error);
        SendErrorResponse(client, nsmount::IpcStatus::kError);
        if (app_mount_ns >= 0) close(app_mount_ns);
        close(daemon);
        close(client);
        return;
    }
    if (app_mount_ns >= 0) close(app_mount_ns);

    nsmount::IpcStatus status = nsmount::IpcStatus::kError;
    std::string space;
    int namespace_fd = -1;
    if (!nsmount::ReceiveResponseWithFd(daemon, status, space, namespace_fd, error)) {
        Log(ANDROID_LOG_ERROR, "companion daemon response failed: " + error);
        SendErrorResponse(client, nsmount::IpcStatus::kError);
        close(daemon);
        close(client);
        return;
    }
    close(daemon);

    if (status != nsmount::IpcStatus::kOk) {
        Log(ANDROID_LOG_WARN, "daemon rejected package " + request.package_name +
                                  " status=" + std::to_string(static_cast<int>(status)));
    } else {
        Log(ANDROID_LOG_INFO, "daemon granted space " + space + " for " +
                                  request.package_name);
    }
    std::string send_error;
    if (!nsmount::SendResponseWithFd(client, nsmount::EncodeResponse(status, space),
                                     namespace_fd, send_error)) {
        Log(ANDROID_LOG_WARN, "companion cannot return response: " + send_error);
    }
    if (namespace_fd >= 0) close(namespace_fd);
    close(client);
}

}  // namespace

REGISTER_ZYGISK_MODULE(NSMountModule)
REGISTER_ZYGISK_COMPANION(CompanionHandler)
