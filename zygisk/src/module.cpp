// SPDX-License-Identifier: Apache-2.0
//
// NSMount Zygisk entry point.
//
// The app process only performs two cheap checks before any IPC: it must be an
// application UID and its package must appear in apps.conf. Unmapped apps
// return immediately. Mapped apps ask the root companion for the held mount
// namespace FD and enter it during preAppSpecialize.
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

#include <cstdio>
#include <string>
#include <vector>

#include "nsmount_config.h"
#include "nsmount_ipc.h"
#include "zygisk.hpp"

namespace {

constexpr const char* kLogTag = "NSMount";
constexpr const char* kDataRoot = "/data/adb/nsmount";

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

bool ReadMappedSpace(const std::string& package, std::string& space, std::string& error) {
    std::string text;
    if (!nsmount::ReadConfigFile(std::string(kDataRoot) + "/apps.conf", text, error, true)) {
        return false;
    }
    std::vector<nsmount::AppMapping> mappings;
    if (!nsmount::ParseAppsConf(text, mappings, error)) return false;
    return nsmount::LookupAppSpace(mappings, package, space);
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
        if (package.empty()) return;

        // This lookup is deliberately the last step before IPC. Any read or
        // parse failure means the package is treated as unmapped; there is no
        // fallback that could create a mount or namespace for an unknown app.
        std::string mapped_space;
        std::string error;
        if (!ReadMappedSpace(package, mapped_space, error)) return;

        const int companion = api_->connectCompanion();
        if (companion < 0) {
            Log(ANDROID_LOG_WARN, "cannot connect companion for " + package);
            return;
        }

        nsmount::Request request;
        request.type = nsmount::RequestType::kGetNamespace;
        request.uid = uid;
        request.pid = static_cast<int32_t>(getpid());
        request.package_name = package;
        if (!nsmount::SendRequest(companion, request, error)) {
            Log(ANDROID_LOG_WARN, "cannot request namespace for " + package + ": " + error);
            close(companion);
            return;
        }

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

        if (status != nsmount::IpcStatus::kOk || namespace_fd < 0 ||
            returned_space != mapped_space) {
            if (namespace_fd >= 0) close(namespace_fd);
            Log(ANDROID_LOG_WARN, "namespace request rejected for " + package);
            return;
        }
        if (setns(namespace_fd, CLONE_NEWNS) != 0) {
            Log(ANDROID_LOG_ERROR,
                "setns failed for " + package + ": " + strerror(errno));
            close(namespace_fd);
            return;
        }
        close(namespace_fd);
        Log(ANDROID_LOG_INFO, "entered space " + mapped_space + " for " + package);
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
        SendErrorResponse(client, nsmount::IpcStatus::kUnauthorized);
        close(client);
        return;
    }

    nsmount::Request request;
    std::string error;
    if (!nsmount::ReceiveRequest(client, request, error)) {
        SendErrorResponse(client, nsmount::IpcStatus::kBadRequest);
        close(client);
        return;
    }
    if (request.type != nsmount::RequestType::kGetNamespace ||
        !nsmount::IsValidPackageName(request.package_name)) {
        SendErrorResponse(client, nsmount::IpcStatus::kBadRequest);
        close(client);
        return;
    }

    const int daemon = ConnectAbstractSocket(nsmount::kDefaultSocketName);
    if (daemon < 0) {
        SendErrorResponse(client, nsmount::IpcStatus::kError);
        close(client);
        return;
    }
    if (!nsmount::SendRequest(daemon, request, error)) {
        SendErrorResponse(client, nsmount::IpcStatus::kError);
        close(daemon);
        close(client);
        return;
    }

    nsmount::IpcStatus status = nsmount::IpcStatus::kError;
    std::string space;
    int namespace_fd = -1;
    if (!nsmount::ReceiveResponseWithFd(daemon, status, space, namespace_fd, error)) {
        SendErrorResponse(client, nsmount::IpcStatus::kError);
        close(daemon);
        close(client);
        return;
    }
    close(daemon);

    std::string send_error;
    nsmount::SendResponseWithFd(client, nsmount::EncodeResponse(status, space), namespace_fd,
                               send_error);
    if (namespace_fd >= 0) close(namespace_fd);
    close(client);
}

}  // namespace

REGISTER_ZYGISK_MODULE(NSMountModule)
REGISTER_ZYGISK_COMPANION(CompanionHandler)
