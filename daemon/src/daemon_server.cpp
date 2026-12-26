// SPDX-License-Identifier: Apache-2.0
#include "daemon_server.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stddef.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <string>
#include <utility>

#include "nsmount_ipc.h"

namespace nsmount {
namespace {

int g_signal_pipe_write = -1;

void SignalHandler(int) {
    if (g_signal_pipe_write >= 0) {
        const char byte = 1;
        // write() is async-signal-safe. A full pipe means a wakeup is already
        // pending, so dropping this byte is harmless.
        const ssize_t ignored = write(g_signal_pipe_write, &byte, 1);
        (void)ignored;
    }
}

bool MakeAbstractAddress(const std::string& name, struct sockaddr_un& address,
                         socklen_t& length, std::string& error) {
    if (name.empty() || name.size() + 1 > sizeof(address.sun_path)) {
        error = "invalid abstract socket name";
        return false;
    }
    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    address.sun_path[0] = '\0';
    memcpy(address.sun_path + 1, name.data(), name.size());
    length = static_cast<socklen_t>(offsetof(struct sockaddr_un, sun_path) + 1 + name.size());
    return true;
}

void LogErrno(const std::string& what) {
    std::fprintf(stderr, "nsmount-daemon: %s: %s\n", what.c_str(), strerror(errno));
}

class ScopedFd {
public:
    ScopedFd() = default;
    explicit ScopedFd(int fd) : fd_(fd) {}
    ~ScopedFd() { Reset(); }
    ScopedFd(const ScopedFd&) = delete;
    ScopedFd& operator=(const ScopedFd&) = delete;

    int get() const { return fd_; }
    void Reset(int fd = -1) {
        if (fd_ >= 0) close(fd_);
        fd_ = fd;
    }

private:
    int fd_ = -1;
};

}  // namespace

DaemonServer::DaemonServer(DaemonServerConfig config, NamespaceManager& manager)
    : config_(std::move(config)), manager_(manager) {}

DaemonServer::~DaemonServer() { Stop(); }

bool DaemonServer::Start(std::string& error) {
    Stop();

    int signal_pipe[2] = {-1, -1};
    if (pipe2(signal_pipe, O_CLOEXEC | O_NONBLOCK) != 0) {
        error = std::string("create signal pipe: ") + strerror(errno);
        return false;
    }
    signal_pipe_read_ = signal_pipe[0];
    signal_pipe_write_ = signal_pipe[1];
    g_signal_pipe_write = signal_pipe_write_;

    struct sigaction action {};
    action.sa_handler = SignalHandler;
    sigemptyset(&action.sa_mask);
    action.sa_flags = SA_RESTART;
    if (sigaction(SIGTERM, &action, nullptr) != 0 ||
        sigaction(SIGINT, &action, nullptr) != 0) {
        error = std::string("install signal handlers: ") + strerror(errno);
        Stop();
        return false;
    }

    listen_fd_ = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (listen_fd_ < 0) {
        error = std::string("create daemon socket: ") + strerror(errno);
        Stop();
        return false;
    }
    struct sockaddr_un address {};
    socklen_t address_length = 0;
    if (!MakeAbstractAddress(config_.socket_name, address, address_length, error)) {
        Stop();
        return false;
    }
    if (bind(listen_fd_, reinterpret_cast<const struct sockaddr*>(&address), address_length) != 0) {
        error = std::string("bind daemon socket @") + config_.socket_name + ": " +
                strerror(errno);
        Stop();
        return false;
    }
    if (listen(listen_fd_, 16) != 0) {
        error = std::string("listen daemon socket: ") + strerror(errno);
        Stop();
        return false;
    }
    std::fprintf(stderr, "nsmount-daemon: listening on @%s\n", config_.socket_name.c_str());
    return true;
}

void DaemonServer::Run() {
    if (listen_fd_ < 0 || signal_pipe_read_ < 0) return;
    struct pollfd fds[2] {};
    fds[0].fd = listen_fd_;
    fds[0].events = POLLIN;
    fds[1].fd = signal_pipe_read_;
    fds[1].events = POLLIN;
    while (true) {
        int ready = 0;
        do {
            ready = poll(fds, 2, -1);
        } while (ready < 0 && errno == EINTR);
        if (ready < 0) {
            LogErrno("poll");
            break;
        }
        if (fds[1].revents != 0) break;
        if (fds[0].revents == 0) continue;
        if ((fds[0].revents & POLLIN) == 0) {
            std::fprintf(stderr, "nsmount-daemon: listener poll error\n");
            break;
        }
        int client = accept4(listen_fd_, nullptr, nullptr, SOCK_CLOEXEC);
        if (client < 0) {
            if (errno == EINTR) continue;
            LogErrno("accept");
            continue;
        }
        HandleClient(client);
        close(client);
    }
}

void DaemonServer::Stop() {
    if (listen_fd_ >= 0) close(listen_fd_);
    listen_fd_ = -1;
    g_signal_pipe_write = -1;
    if (signal_pipe_read_ >= 0) close(signal_pipe_read_);
    if (signal_pipe_write_ >= 0) close(signal_pipe_write_);
    signal_pipe_read_ = -1;
    signal_pipe_write_ = -1;
}

bool DaemonServer::HandleClient(int client_fd) {
    struct timeval timeout {};
    timeout.tv_sec = 5;
    timeout.tv_usec = 0;
    setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    setsockopt(client_fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

    struct ucred credentials {};
    socklen_t credential_length = sizeof(credentials);
    if (getsockopt(client_fd, SOL_SOCKET, SO_PEERCRED, &credentials, &credential_length) != 0 ||
        credential_length != sizeof(credentials)) {
        std::fprintf(stderr, "nsmount-daemon: cannot read peer credentials: %s\n",
                     strerror(errno));
        return false;
    }
    if (credentials.uid != 0) {
        std::string error;
        SendResponseWithFd(client_fd, EncodeResponse(IpcStatus::kUnauthorized, ""), -1, error);
        std::fprintf(stderr, "nsmount-daemon: rejected non-root uid %d\n",
                     static_cast<int>(credentials.uid));
        return false;
    }

    Request request;
    std::string error;
    int request_mount_ns_fd = -1;
    if (!ReceiveRequestWithFd(client_fd, request, request_mount_ns_fd, error)) {
        SendResponseWithFd(client_fd, EncodeResponse(IpcStatus::kBadRequest, ""), -1, error);
        std::fprintf(stderr, "nsmount-daemon: invalid request: %s\n", error.c_str());
        return false;
    }
    ScopedFd app_mount_ns(request_mount_ns_fd);

    if (request.type == RequestType::kPing) {
        if (!SendResponseWithFd(client_fd, EncodeResponse(IpcStatus::kOk, ""), -1, error)) {
            std::fprintf(stderr, "nsmount-daemon: ping reply failed: %s\n", error.c_str());
        }
        return true;
    }
    if (request.type != RequestType::kResolveMapping &&
        request.type != RequestType::kApplyNamespace &&
        request.type != RequestType::kGetNamespace) {
        SendResponseWithFd(client_fd, EncodeResponse(IpcStatus::kBadRequest, ""), -1, error);
        return false;
    }
    if (!IsValidPackageName(request.package_name)) {
        SendResponseWithFd(client_fd, EncodeResponse(IpcStatus::kBadRequest, ""), -1, error);
        return false;
    }

    std::fprintf(stderr,
                 "nsmount-daemon: request type=%d uid=%d pid=%d package=%s data_dir=%s "
                 "ns_fd=%s\n",
                 static_cast<int>(request.type), static_cast<int>(request.uid),
                 static_cast<int>(request.pid), request.package_name.c_str(),
                 request.app_data_dir.c_str(),
                 app_mount_ns.get() >= 0 ? "yes" : "no");

    std::string space_id;
    bool found = false;
    if (!manager_.ResolvePackage(request.package_name, space_id, found, error)) {
        SendResponseWithFd(client_fd, EncodeResponse(IpcStatus::kError, ""), -1, error);
        std::fprintf(stderr, "nsmount-daemon: cannot resolve package %s: %s\n",
                     request.package_name.c_str(), error.c_str());
        return false;
    }
    if (!found) {
        std::fprintf(stderr, "nsmount-daemon: package is not mapped: %s\n",
                     request.package_name.c_str());
        if (!SendResponseWithFd(client_fd, EncodeResponse(IpcStatus::kNotFound, ""), -1,
                                error)) {
            std::fprintf(stderr, "nsmount-daemon: not-found reply failed: %s\n", error.c_str());
        }
        return true;
    }

    AppAccessHint access_hint;
    access_hint.uid = request.uid;
    access_hint.gid = request.gid;
    access_hint.package_name = request.package_name;
    access_hint.app_data_dir = request.app_data_dir;

    if (request.type == RequestType::kResolveMapping) {
        if (!SendResponseWithFd(client_fd, EncodeResponse(IpcStatus::kOk, space_id), -1,
                                error)) {
            std::fprintf(stderr, "nsmount-daemon: resolve reply failed: %s\n", error.c_str());
            return false;
        }
        std::fprintf(stderr, "nsmount-daemon: resolved package %s to space %s\n",
                     request.package_name.c_str(), space_id.c_str());
        return true;
    }

    if (request.type == RequestType::kApplyNamespace) {
        if (app_mount_ns.get() < 0) {
            SendResponseWithFd(client_fd, EncodeResponse(IpcStatus::kBadRequest, ""), -1,
                               error);
            std::fprintf(stderr,
                         "nsmount-daemon: apply request for %s is missing namespace FD\n",
                         request.package_name.c_str());
            return false;
        }
        if (!manager_.ApplyToNamespace(space_id, access_hint, app_mount_ns.get(), error)) {
            SendResponseWithFd(client_fd, EncodeResponse(IpcStatus::kError, ""), -1, error);
            std::fprintf(stderr, "nsmount-daemon: cannot apply space %s to %s: %s\n",
                         space_id.c_str(), request.package_name.c_str(), error.c_str());
            return false;
        }
        if (!SendResponseWithFd(client_fd, EncodeResponse(IpcStatus::kOk, space_id), -1,
                                error)) {
            std::fprintf(stderr, "nsmount-daemon: apply reply failed: %s\n", error.c_str());
            return false;
        }
        std::fprintf(stderr,
                     "nsmount-daemon: applied space %s to final namespace of %s "
                     "(uid=%d pid=%d)\n",
                     space_id.c_str(), request.package_name.c_str(),
                     static_cast<int>(request.uid), static_cast<int>(request.pid));
        return true;
    }

    // Legacy kGetNamespace path. It is no longer used by the Zygisk module.
    int namespace_fd = -1;
    if (!manager_.GetNamespace(space_id, access_hint, app_mount_ns.get(), namespace_fd,
                               error)) {
        SendResponseWithFd(client_fd, EncodeResponse(IpcStatus::kError, ""), -1, error);
        std::fprintf(stderr, "nsmount-daemon: cannot prepare space %s: %s\n",
                     space_id.c_str(), error.c_str());
        return false;
    }
    const bool sent = SendResponseWithFd(
        client_fd, EncodeResponse(IpcStatus::kOk, space_id), namespace_fd, error);
    close(namespace_fd);
    if (!sent) {
        std::fprintf(stderr, "nsmount-daemon: namespace reply failed: %s\n", error.c_str());
        return false;
    }
    std::fprintf(stderr,
                 "nsmount-daemon: granted legacy holder space %s to package %s "
                 "(uid=%d pid=%d)\n",
                 space_id.c_str(), request.package_name.c_str(),
                 static_cast<int>(request.uid), static_cast<int>(request.pid));
    return true;
}

}  // namespace nsmount
