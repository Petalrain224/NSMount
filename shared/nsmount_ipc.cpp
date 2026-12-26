// SPDX-License-Identifier: Apache-2.0
#include "nsmount_ipc.h"

#include <errno.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <vector>

namespace nsmount {
namespace {

void AppendU32(std::string& out, uint32_t value) {
    out.push_back(static_cast<char>(value & 0xffu));
    out.push_back(static_cast<char>((value >> 8) & 0xffu));
    out.push_back(static_cast<char>((value >> 16) & 0xffu));
    out.push_back(static_cast<char>((value >> 24) & 0xffu));
}

void AppendI32(std::string& out, int32_t value) {
    AppendU32(out, static_cast<uint32_t>(value));
}

bool ReadU32(const char* data, size_t length, size_t& offset, uint32_t& value) {
    if (length - offset < 4) return false;
    const auto* p = reinterpret_cast<const unsigned char*>(data + offset);
    value = static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
            (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
    offset += 4;
    return true;
}

bool ReadI32(const char* data, size_t length, size_t& offset, int32_t& value) {
    uint32_t raw = 0;
    if (!ReadU32(data, length, offset, raw)) return false;
    value = static_cast<int32_t>(raw);
    return true;
}

bool ReadExactInternal(int fd, void* data, size_t size, std::string& error) {
    auto* bytes = static_cast<char*>(data);
    size_t done = 0;
    while (done < size) {
        const ssize_t count = read(fd, bytes + done, size - done);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) {
            error = count == 0 ? "IPC peer closed the connection"
                               : std::string("IPC read failed: ") + strerror(errno);
            return false;
        }
        done += static_cast<size_t>(count);
    }
    return true;
}

int ExtractReceivedFd(struct msghdr& message) {
    int received_fd = -1;
    for (struct cmsghdr* cmsg = CMSG_FIRSTHDR(&message); cmsg != nullptr;
         cmsg = CMSG_NXTHDR(&message, cmsg)) {
        if (cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS ||
            cmsg->cmsg_len < CMSG_LEN(0)) {
            continue;
        }
        const size_t data_length = cmsg->cmsg_len - CMSG_LEN(0);
        const unsigned char* data =
            reinterpret_cast<const unsigned char*>(CMSG_DATA(cmsg));
        for (size_t offset = 0; offset + sizeof(int) <= data_length;
             offset += sizeof(int)) {
            int fd = -1;
            memcpy(&fd, data + offset, sizeof(fd));
            if (received_fd < 0) {
                received_fd = fd;
            } else {
                // Senders in this protocol attach at most one FD. Close any
                // unexpected extras rather than leaking them.
                close(fd);
            }
        }
    }
    if ((message.msg_flags & MSG_CTRUNC) != 0) {
        if (received_fd >= 0) close(received_fd);
        return -2;
    }
    return received_fd;
}

int ExtractReceivedFds(struct msghdr& message, std::vector<int>& out) {
    out.clear();
    for (struct cmsghdr* cmsg = CMSG_FIRSTHDR(&message); cmsg != nullptr;
         cmsg = CMSG_NXTHDR(&message, cmsg)) {
        if (cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS ||
            cmsg->cmsg_len < CMSG_LEN(0)) {
            continue;
        }
        const size_t data_length = cmsg->cmsg_len - CMSG_LEN(0);
        const unsigned char* data =
            reinterpret_cast<const unsigned char*>(CMSG_DATA(cmsg));
        for (size_t offset = 0; offset + sizeof(int) <= data_length;
             offset += sizeof(int)) {
            int fd = -1;
            memcpy(&fd, data + offset, sizeof(fd));
            out.push_back(fd);
        }
    }
    if ((message.msg_flags & MSG_CTRUNC) != 0) {
        for (int fd : out) close(fd);
        out.clear();
        return -2;
    }
    return 0;
}

}  // namespace

std::string EncodeRequest(const Request& request) {
    if (request.package_name.size() > kMaxPackageBytes ||
        request.app_data_dir.size() > kMaxAppDataDirBytes) {
        return {};
    }
    std::string out;
    out.reserve(36 + request.package_name.size() + request.app_data_dir.size());
    AppendU32(out, kIpcMagic);
    AppendU32(out, kIpcVersion);
    AppendU32(out, static_cast<uint32_t>(request.type));
    AppendI32(out, request.uid);
    AppendI32(out, request.pid);
    AppendI32(out, request.gid);
    AppendU32(out, static_cast<uint32_t>(request.package_name.size()));
    out.append(request.package_name);
    AppendU32(out, static_cast<uint32_t>(request.app_data_dir.size()));
    out.append(request.app_data_dir);
    return out;
}

bool DecodeRequest(const std::string& payload, Request& out, std::string& error) {
    size_t offset = 0;
    uint32_t magic = 0;
    uint32_t version = 0;
    uint32_t type = 0;
    uint32_t package_length = 0;
    uint32_t app_data_dir_length = 0;
    if (!ReadU32(payload.data(), payload.size(), offset, magic) ||
        !ReadU32(payload.data(), payload.size(), offset, version) ||
        !ReadU32(payload.data(), payload.size(), offset, type) ||
        !ReadI32(payload.data(), payload.size(), offset, out.uid) ||
        !ReadI32(payload.data(), payload.size(), offset, out.pid) ||
        !ReadI32(payload.data(), payload.size(), offset, out.gid) ||
        !ReadU32(payload.data(), payload.size(), offset, package_length)) {
        error = "truncated IPC request";
        return false;
    }
    if (magic != kIpcMagic || version != kIpcVersion) {
        error = "unsupported IPC magic/version";
        return false;
    }
    if (type != static_cast<uint32_t>(RequestType::kGetNamespace) &&
        type != static_cast<uint32_t>(RequestType::kPing) &&
        type != static_cast<uint32_t>(RequestType::kResolveMapping) &&
        type != static_cast<uint32_t>(RequestType::kApplyNamespace)) {
        error = "unknown IPC request type";
        return false;
    }
    if (package_length > kMaxPackageBytes ||
        payload.size() - offset < package_length) {
        error = "invalid package field length";
        return false;
    }
    out.type = static_cast<RequestType>(type);
    out.package_name.assign(payload, offset, package_length);
    offset += package_length;
    if (!ReadU32(payload.data(), payload.size(), offset, app_data_dir_length)) {
        error = "truncated IPC request app data directory";
        return false;
    }
    if (app_data_dir_length > kMaxAppDataDirBytes ||
        payload.size() - offset != app_data_dir_length) {
        error = "invalid app data directory field length";
        return false;
    }
    out.app_data_dir.assign(payload, offset, app_data_dir_length);
    return true;
}


bool SendRequestWithFd(int socket_fd, const Request& request, int passing_fd,
                       std::string& error) {
    const std::string payload = EncodeRequest(request);
    if (payload.empty()) {
        error = "invalid IPC request";
        return false;
    }
    std::string framed;
    framed.reserve(4 + payload.size());
    AppendU32(framed, static_cast<uint32_t>(payload.size()));
    framed.append(payload);

    struct iovec iov {};
    iov.iov_base = framed.data();
    iov.iov_len = framed.size();
    struct msghdr message {};
    message.msg_iov = &iov;
    message.msg_iovlen = 1;
    alignas(struct cmsghdr) char control[CMSG_SPACE(sizeof(int))] {};
    if (passing_fd >= 0) {
        message.msg_control = control;
        message.msg_controllen = sizeof(control);
        struct cmsghdr* cmsg = CMSG_FIRSTHDR(&message);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(cmsg), &passing_fd, sizeof(int));
    }
    size_t sent = 0;
    bool fd_sent = false;
    while (sent < framed.size()) {
        iov.iov_base = framed.data() + sent;
        iov.iov_len = framed.size() - sent;
        message.msg_iov = &iov;
        message.msg_iovlen = 1;
        if (passing_fd >= 0 && !fd_sent) {
            message.msg_control = control;
            message.msg_controllen = sizeof(control);
            struct cmsghdr* cmsg = CMSG_FIRSTHDR(&message);
            cmsg->cmsg_level = SOL_SOCKET;
            cmsg->cmsg_type = SCM_RIGHTS;
            cmsg->cmsg_len = CMSG_LEN(sizeof(int));
            memcpy(CMSG_DATA(cmsg), &passing_fd, sizeof(int));
        } else {
            message.msg_control = nullptr;
            message.msg_controllen = 0;
        }
        ssize_t count = 0;
        do {
            count = sendmsg(socket_fd, &message, MSG_NOSIGNAL);
        } while (count < 0 && errno == EINTR);
        if (count <= 0) {
            error = std::string("IPC request sendmsg failed: ") + strerror(errno);
            return false;
        }
        sent += static_cast<size_t>(count);
        if (passing_fd >= 0) fd_sent = true;
    }
    return true;
}

bool SendRequest(int socket_fd, const Request& request, std::string& error) {
    return SendRequestWithFd(socket_fd, request, -1, error);
}

bool ReceiveRequestWithFd(int socket_fd, Request& out, int& received_fd,
                          std::string& error) {
    received_fd = -1;
    // A request is tiny (<= 8 KiB plus its 4-byte length). sendmsg() writes the
    // frame in one call; receive it together with SCM_RIGHTS and then complete
    // the frame with ReadExact if the stream was split.
    char buffer[8196] {};
    struct iovec iov {};
    iov.iov_base = buffer;
    iov.iov_len = sizeof(buffer);
    struct msghdr message {};
    message.msg_iov = &iov;
    message.msg_iovlen = 1;
    alignas(struct cmsghdr) char control[CMSG_SPACE(sizeof(int))] {};
    message.msg_control = control;
    message.msg_controllen = sizeof(control);

    ssize_t count = 0;
    do {
        count = recvmsg(socket_fd, &message, MSG_CMSG_CLOEXEC);
    } while (count < 0 && errno == EINTR);
    if (count <= 0) {
        error = count == 0 ? "IPC peer closed the connection"
                           : std::string("IPC request recvmsg failed: ") + strerror(errno);
        return false;
    }
    received_fd = ExtractReceivedFd(message);
    if (received_fd == -2) {
        received_fd = -1;
        error = "IPC request control data was truncated";
        return false;
    }

    size_t received = static_cast<size_t>(count);
    if (received < 4) {
        std::string read_error;
        if (!ReadExact(socket_fd, buffer + received, 4 - received, read_error)) {
            error = read_error;
            if (received_fd >= 0) close(received_fd);
            received_fd = -1;
            return false;
        }
        received = 4;
    }
    const auto* length_bytes = reinterpret_cast<const unsigned char*>(buffer);
    const uint32_t length = static_cast<uint32_t>(length_bytes[0]) |
                            (static_cast<uint32_t>(length_bytes[1]) << 8) |
                            (static_cast<uint32_t>(length_bytes[2]) << 16) |
                            (static_cast<uint32_t>(length_bytes[3]) << 24);
    if (length == 0 || length > 8192) {
        error = "invalid IPC request frame length";
        if (received_fd >= 0) close(received_fd);
        received_fd = -1;
        return false;
    }
    const size_t frame_size = 4 + static_cast<size_t>(length);
    if (received < frame_size) {
        std::string read_error;
        if (!ReadExact(socket_fd, buffer + received, frame_size - received, read_error)) {
            error = read_error;
            if (received_fd >= 0) close(received_fd);
            received_fd = -1;
            return false;
        }
        received = frame_size;
    }
    if (received != frame_size) {
        error = "unexpected IPC request frame size";
        if (received_fd >= 0) close(received_fd);
        received_fd = -1;
        return false;
    }
    const std::string payload(buffer + 4, length);
    if (!DecodeRequest(payload, out, error)) {
        if (received_fd >= 0) close(received_fd);
        received_fd = -1;
        return false;
    }
    return true;
}

bool ReceiveRequest(int socket_fd, Request& out, std::string& error) {
    int received_fd = -1;
    if (!ReceiveRequestWithFd(socket_fd, out, received_fd, error)) return false;
    if (received_fd >= 0) close(received_fd);
    return true;
}

std::string EncodeResponse(IpcStatus status, const std::string& space_id) {
    if (space_id.size() > kMaxSpaceIdBytes) return {};
    std::string out;
    out.reserve(12 + space_id.size());
    AppendU32(out, kIpcMagic);
    AppendU32(out, static_cast<uint32_t>(status));
    AppendU32(out, static_cast<uint32_t>(space_id.size()));
    out.append(space_id);
    return out;
}

bool DecodeResponse(const std::string& payload, IpcStatus& status,
                    std::string& space_id, std::string& error) {
    size_t offset = 0;
    uint32_t magic = 0;
    uint32_t raw_status = 0;
    uint32_t length = 0;
    if (!ReadU32(payload.data(), payload.size(), offset, magic) ||
        !ReadU32(payload.data(), payload.size(), offset, raw_status) ||
        !ReadU32(payload.data(), payload.size(), offset, length)) {
        error = "truncated IPC response";
        return false;
    }
    if (magic != kIpcMagic || raw_status > static_cast<uint32_t>(IpcStatus::kUnauthorized)) {
        error = "invalid IPC response";
        return false;
    }
    if (length > kMaxSpaceIdBytes || payload.size() - offset != length) {
        error = "invalid response space id";
        return false;
    }
    status = static_cast<IpcStatus>(raw_status);
    space_id.assign(payload, offset, length);
    return true;
}

bool ReadExact(int fd, void* data, size_t size, std::string& error) {
    return ReadExactInternal(fd, data, size, error);
}

bool WriteExact(int fd, const void* data, size_t size, std::string& error) {
    const auto* bytes = static_cast<const char*>(data);
    size_t done = 0;
    while (done < size) {
        const ssize_t count = write(fd, bytes + done, size - done);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) {
            error = std::string("IPC write failed: ") + strerror(errno);
            return false;
        }
        done += static_cast<size_t>(count);
    }
    return true;
}

bool SendResponseWithFds(int socket_fd, const std::string& payload,
                         const std::vector<int>& passing_fds, std::string& error) {
    if (payload.size() > 1024) {
        error = "IPC response too large";
        return false;
    }
    if (passing_fds.size() > kMaxResponseFds) {
        error = "too many FDs in IPC response";
        return false;
    }
    struct iovec iov {};
    iov.iov_base = const_cast<char*>(payload.data());
    iov.iov_len = payload.size();
    struct msghdr message {};
    message.msg_iov = &iov;
    message.msg_iovlen = 1;
    std::vector<char> control;
    if (!passing_fds.empty()) {
        control.resize(CMSG_SPACE(sizeof(int) * passing_fds.size()));
        memset(control.data(), 0, control.size());
        message.msg_control = control.data();
        message.msg_controllen = control.size();
        struct cmsghdr* cmsg = CMSG_FIRSTHDR(&message);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = CMSG_LEN(sizeof(int) * passing_fds.size());
        memcpy(CMSG_DATA(cmsg), passing_fds.data(), sizeof(int) * passing_fds.size());
    }
    size_t sent = 0;
    bool fd_sent = false;
    while (sent < payload.size()) {
        iov.iov_base = const_cast<char*>(payload.data() + sent);
        iov.iov_len = payload.size() - sent;
        message.msg_iov = &iov;
        message.msg_iovlen = 1;
        if (!passing_fds.empty() && !fd_sent) {
            message.msg_control = control.data();
            message.msg_controllen = control.size();
            struct cmsghdr* cmsg = CMSG_FIRSTHDR(&message);
            cmsg->cmsg_level = SOL_SOCKET;
            cmsg->cmsg_type = SCM_RIGHTS;
            cmsg->cmsg_len = CMSG_LEN(sizeof(int) * passing_fds.size());
            memcpy(CMSG_DATA(cmsg), passing_fds.data(), sizeof(int) * passing_fds.size());
        } else {
            message.msg_control = nullptr;
            message.msg_controllen = 0;
        }
        ssize_t count = 0;
        do {
            count = sendmsg(socket_fd, &message, MSG_NOSIGNAL);
        } while (count < 0 && errno == EINTR);
        if (count <= 0) {
            error = std::string("IPC sendmsg failed: ") + strerror(errno);
            return false;
        }
        sent += static_cast<size_t>(count);
        if (!passing_fds.empty()) fd_sent = true;
    }
    if (payload.empty() && !passing_fds.empty()) {
        // Responses are never empty in this protocol, but keep the message
        // path complete if a caller ever sends one.
        ssize_t count = 0;
        do {
            count = sendmsg(socket_fd, &message, MSG_NOSIGNAL);
        } while (count < 0 && errno == EINTR);
        if (count < 0) {
            error = std::string("IPC sendmsg failed: ") + strerror(errno);
            return false;
        }
    }
    return true;
}

bool SendResponseWithFd(int socket_fd, const std::string& payload, int passing_fd,
                        std::string& error) {
    std::vector<int> fds;
    if (passing_fd >= 0) fds.push_back(passing_fd);
    return SendResponseWithFds(socket_fd, payload, fds, error);
}

bool ReceiveResponseWithFds(int socket_fd, IpcStatus& status, std::string& space_id,
                            std::vector<int>& received_fds, std::string& error) {
    received_fds.clear();
    char buffer[512] {};
    struct iovec iov {};
    iov.iov_base = buffer;
    iov.iov_len = sizeof(buffer);
    struct msghdr message {};
    message.msg_iov = &iov;
    message.msg_iovlen = 1;
    alignas(struct cmsghdr) char control[CMSG_SPACE(sizeof(int) * kMaxResponseFds)] {};
    message.msg_control = control;
    message.msg_controllen = sizeof(control);

    ssize_t count;
    do {
        count = recvmsg(socket_fd, &message, MSG_CMSG_CLOEXEC);
    } while (count < 0 && errno == EINTR);
    if (count <= 0) {
        error = count == 0 ? "IPC peer closed the connection"
                           : std::string("IPC recvmsg failed: ") + strerror(errno);
        return false;
    }
    if (ExtractReceivedFds(message, received_fds) == -2) {
        error = "IPC response control data was truncated";
        return false;
    }
    std::string payload(buffer, static_cast<size_t>(count));
    const auto fail = [&](const std::string& message_text) {
        for (int fd : received_fds) close(fd);
        received_fds.clear();
        error = message_text;
        return false;
    };
    if (payload.size() < 12) {
        char rest[12] {};
        std::string read_error;
        if (!ReadExactInternal(socket_fd, rest, 12 - payload.size(), read_error)) {
            return fail(read_error);
        }
        payload.append(rest, 12 - payload.size());
    }
    size_t offset = 8;
    uint32_t length = 0;
    if (!ReadU32(payload.data(), payload.size(), offset, length) ||
        length > kMaxSpaceIdBytes) {
        return fail("invalid IPC response length");
    }
    if (payload.size() < 12 + length) {
        std::vector<char> rest(12 + length - payload.size());
        std::string read_error;
        if (!ReadExactInternal(socket_fd, rest.data(), rest.size(), read_error)) {
            return fail(read_error);
        }
        payload.append(rest.data(), rest.size());
    }
    if (payload.size() != 12 + length) {
        return fail("unexpected IPC response size");
    }
    if (!DecodeResponse(payload, status, space_id, error)) {
        for (int fd : received_fds) close(fd);
        received_fds.clear();
        return false;
    }
    return true;
}

bool ReceiveResponseWithFd(int socket_fd, IpcStatus& status, std::string& space_id,
                           int& received_fd, std::string& error) {
    received_fd = -1;
    std::vector<int> fds;
    if (!ReceiveResponseWithFds(socket_fd, status, space_id, fds, error)) {
        for (int fd : fds) close(fd);
        return false;
    }
    if (fds.size() > 1) {
        for (int fd : fds) close(fd);
        error = "unexpected multiple FDs in IPC response";
        return false;
    }
    if (!fds.empty()) received_fd = fds[0];
    return true;
}

}  // namespace nsmount
