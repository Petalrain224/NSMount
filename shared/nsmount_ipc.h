// SPDX-License-Identifier: Apache-2.0
//
// Minimal, versioned IPC used between:
//   app process (Zygisk preAppSpecialize)
//       -> Zygisk root companion
//       -> nsmount-daemon
//       -> namespace FD back to the app process.
//
// Only root peers may ask the daemon for a namespace. The protocol carries a
// package name and returns an already-open namespace FD over SCM_RIGHTS; it
// never accepts shell commands or arbitrary paths from the app process.
#ifndef NSMOUNT_IPC_H
#define NSMOUNT_IPC_H

#include <cstdint>
#include <string>

namespace nsmount {

constexpr uint32_t kIpcMagic = 0x4e534d31u;  // "NSM1"
constexpr uint32_t kIpcVersion = 2;
constexpr uint32_t kMaxPackageBytes = 255;
constexpr uint32_t kMaxSpaceIdBytes = 64;
constexpr uint32_t kMaxAppDataDirBytes = 4096;

enum class RequestType : uint32_t {
    kGetNamespace = 1,
    kPing = 2,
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
// most one SCM_RIGHTS FD (the requester's mount namespace FD). The plain
// wrappers are equivalent to passing -1 and are kept for ping/test callers.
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

// Receives a response, including an optional SCM_RIGHTS FD. The FD is set to
// -1 when absent. The caller owns it and must close it.
bool ReceiveResponseWithFd(int socket_fd, IpcStatus& status, std::string& space_id,
                           int& received_fd, std::string& error);

}  // namespace nsmount

#endif  // NSMOUNT_IPC_H
