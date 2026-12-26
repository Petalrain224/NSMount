// SPDX-License-Identifier: Apache-2.0
//
// Minimal, versioned IPC used between:
//   app process (Zygisk pre/postAppSpecialize)
//       -> Zygisk root companion
//       -> nsmount-daemon.
//
// The pre-specialization phase only resolves whether a package is mapped. The
// post-specialization phase attaches the process's final mount-namespace FD so
// the daemon can apply the configured mounts after Android has finished
// building the app-specific mount view. Only root peers may talk to the daemon;
// the protocol never accepts shell commands or arbitrary paths.
#ifndef NSMOUNT_IPC_H
#define NSMOUNT_IPC_H

#include <cstdint>
#include <string>
#include <vector>

namespace nsmount {

constexpr uint32_t kIpcMagic = 0x4e534d31u;  // "NSM1"
constexpr uint32_t kIpcVersion = 3;
constexpr uint32_t kMaxPackageBytes = 255;
constexpr uint32_t kMaxSpaceIdBytes = 64;
constexpr uint32_t kMaxAppDataDirBytes = 4096;

enum class RequestType : uint32_t {
    // Legacy held-namespace lookup kept for protocol compatibility.
    kGetNamespace = 1,
    kPing = 2,
    // Authoritative apps.conf lookup resolved by the root daemon before app
    // specialization. Unmapped packages receive kNotFound and perform no
    // namespace or mount work.
    kResolveMapping = 3,
    // Apply mounts to the final namespace FD supplied by the root companion.
    kApplyNamespace = 4,
};

enum class IpcStatus : uint32_t {
    kOk = 0,
    kError = 1,
    kNotFound = 2,
    kBadRequest = 3,
    kUnauthorized = 4,
};

struct Request {
    RequestType type = RequestType::kPing;
    int32_t uid = -1;
    int32_t pid = -1;
    int32_t gid = -1;
    std::string package_name;
    // Exact data directory reported by Zygisk in preAppSpecialize. The daemon
    // uses it only as a hint to resolve access=app ownership and SELinux
    // context; package authorization still comes from apps.conf.
    std::string app_data_dir;
};

std::string EncodeRequest(const Request& request);
bool DecodeRequest(const std::string& payload, Request& out, std::string& error);

std::string EncodeResponse(IpcStatus status, const std::string& space_id);
bool DecodeResponse(const std::string& payload, IpcStatus& status,
                    std::string& space_id, std::string& error);

// Blocking exact read/write helpers. Both return false on EOF or error.
bool ReadExact(int fd, void* data, size_t size, std::string& error);
bool WriteExact(int fd, const void* data, size_t size, std::string& error);

// Length-prefixed request framing. Requests use a 4-byte little-endian payload
// length followed by the EncodeRequest() payload. The WithFd variants attach at
// most one SCM_RIGHTS FD (either a control socket or the final mount-namespace
// FD). The plain wrappers are equivalent to passing -1 and are kept for
// ping/test callers.
bool SendRequest(int socket_fd, const Request& request, std::string& error);
bool ReceiveRequest(int socket_fd, Request& out, std::string& error);
bool SendRequestWithFd(int socket_fd, const Request& request, int passing_fd,
                       std::string& error);
// On success, received_fd is -1 when no FD was attached. The caller owns it.
bool ReceiveRequestWithFd(int socket_fd, Request& out, int& received_fd,
                          std::string& error);

// Sends a response and optionally attaches one FD. The payload is encoded with
// EncodeResponse().
bool SendResponseWithFd(int socket_fd, const std::string& payload, int passing_fd,
                        std::string& error);

// Variant that can attach up to kMaxResponseFds descriptors in one message.
// Used when the companion returns both the space namespace FD and the shared
// post-specialize control page to the app.
constexpr size_t kMaxResponseFds = 4;
bool SendResponseWithFds(int socket_fd, const std::string& payload,
                         const std::vector<int>& passing_fds, std::string& error);

// Receives a response, including optional SCM_RIGHTS FDs. The caller owns all
// returned descriptors and must close them.
bool ReceiveResponseWithFds(int socket_fd, IpcStatus& status, std::string& space_id,
                            std::vector<int>& received_fds, std::string& error);

// Single-FD compatibility wrapper. A response carrying more than one FD is
// rejected as a protocol error.
bool ReceiveResponseWithFd(int socket_fd, IpcStatus& status, std::string& space_id,
                           int& received_fd, std::string& error);

}  // namespace nsmount

#endif  // NSMOUNT_IPC_H
