// SPDX-License-Identifier: Apache-2.0
#ifndef NSMOUNT_DAEMON_SERVER_H
#define NSMOUNT_DAEMON_SERVER_H

#include <string>

#include "namespace_manager.h"

namespace nsmount {

struct DaemonServerConfig {
    std::string socket_name = kDefaultSocketName;
};

// Minimal single-threaded abstract-Unix-socket server. It intentionally
// exposes only kPing and kGetNamespace; no path or command is accepted from a
// client. The listening peer must be root, and every namespace request is
// checked against apps.conf before a namespace FD is returned.
class DaemonServer {
public:
    DaemonServer(DaemonServerConfig config, NamespaceManager& manager);
    ~DaemonServer();

    DaemonServer(const DaemonServer&) = delete;
    DaemonServer& operator=(const DaemonServer&) = delete;

    bool Start(std::string& error);
    void Run();
    void Stop();

private:
    bool HandleClient(int client_fd);

    DaemonServerConfig config_;
    NamespaceManager& manager_;
    int listen_fd_ = -1;
    int signal_pipe_read_ = -1;
    int signal_pipe_write_ = -1;
};

}  // namespace nsmount

#endif  // NSMOUNT_DAEMON_SERVER_H
