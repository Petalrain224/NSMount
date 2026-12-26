// SPDX-License-Identifier: Apache-2.0
#include "namespace_manager.h"

#include "mount_engine.h"
#include "nsmount_ipc.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace nsmount {
namespace {

constexpr uint32_t kHolderCmdAddPid = 1;
constexpr uint32_t kHolderCmdPrepareTmpfs = 2;
constexpr uint32_t kHolderCmdShutdown = 3;
constexpr uint32_t kHolderMaxFrameBytes = 1024 * 1024;

std::string ErrnoMessage(const std::string& what) {
    return what + ": " + strerror(errno);
}

bool EnsureDirectoryTree(const std::string& path, mode_t mode, std::string& error) {
    if (!IsSafeAbsolutePath(path)) {
        error = "unsafe directory path: " + path;
        return false;
    }
    int fd = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) {
        error = ErrnoMessage("open /");
        return false;
    }
    size_t start = 1;
    while (start < path.size()) {
        const size_t slash = path.find('/', start);
        const std::string part = path.substr(
            start, slash == std::string::npos ? std::string::npos : slash - start);
        if (part.empty()) {
            close(fd);
            error = "empty path component in " + path;
            return false;
        }
        int next = openat(fd, part.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (next < 0 && errno == ENOENT) {
            if (mkdirat(fd, part.c_str(), mode) != 0 && errno != EEXIST) {
                error = ErrnoMessage("mkdir " + path);
                close(fd);
                return false;
            }
            next = openat(fd, part.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        }
        close(fd);
        fd = next;
        if (fd < 0) {
            error = ErrnoMessage("open directory " + path);
            return false;
        }
        if (slash == std::string::npos) break;
        start = slash + 1;
    }
    struct stat st {};
    const bool safe = fstat(fd, &st) == 0 && S_ISDIR(st.st_mode) &&
                      st.st_uid == geteuid() && (st.st_mode & 0022) == 0;
    close(fd);
    if (!safe) {
        error = "directory is not owned by the daemon UID or is group/world writable: " + path;
        return false;
    }
    return true;
}

bool CreateOrValidateFile(const std::string& directory, const std::string& name,
                          std::string& error) {
    const int dir = open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir < 0) {
        error = ErrnoMessage("open config directory");
        return false;
    }
    int fd = openat(dir, name.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
                    0600);
    if (fd >= 0) {
        close(fd);
        close(dir);
        return true;
    }
    if (errno != EEXIST) {
        error = ErrnoMessage("create " + directory + "/" + name);
        close(dir);
        return false;
    }
    fd = openat(dir, name.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    close(dir);
    if (fd < 0) {
        error = ErrnoMessage("open existing " + directory + "/" + name);
        return false;
    }
    struct stat st {};
    const bool ok = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
                    st.st_uid == geteuid() && (st.st_mode & 0022) == 0;
    close(fd);
    if (!ok) {
        error = "config path is not a safe root-owned regular file: " + directory + "/" + name;
        return false;
    }
    return true;
}

void CloseExtraFds(int keep_a, int keep_b) {
    const long max_fd = sysconf(_SC_OPEN_MAX);
    const long limit = max_fd > 0 && max_fd < 65536 ? max_fd : 65536;
    for (long fd = 3; fd < limit; ++fd) {
        const int raw = static_cast<int>(fd);
        if (raw != keep_a && raw != keep_b) close(raw);
    }
}

void EnsureFdAtLeast3(int& fd) {
    if (fd < 0 || fd >= 3) return;
    const int moved = fcntl(fd, F_DUPFD_CLOEXEC, 3);
    if (moved >= 0) {
        close(fd);
        fd = moved;
    }
}

void AppendU32(std::string& out, uint32_t value) {
    out.push_back(static_cast<char>(value & 0xffu));
    out.push_back(static_cast<char>((value >> 8) & 0xffu));
    out.push_back(static_cast<char>((value >> 16) & 0xffu));
    out.push_back(static_cast<char>((value >> 24) & 0xffu));
}

void AppendI32(std::string& out, int32_t value) {
    AppendU32(out, static_cast<uint32_t>(value));
}

void AppendString(std::string& out, const std::string& value) {
    AppendU32(out, static_cast<uint32_t>(value.size()));
    out.append(value);
}

bool ReadU32(const std::string& data, size_t& offset, uint32_t& value) {
    if (data.size() - offset < 4) return false;
    const auto* p = reinterpret_cast<const unsigned char*>(data.data() + offset);
    value = static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
            (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
    offset += 4;
    return true;
}

bool ReadI32(const std::string& data, size_t& offset, int32_t& value) {
    uint32_t raw = 0;
    if (!ReadU32(data, offset, raw)) return false;
    value = static_cast<int32_t>(raw);
    return true;
}

bool ReadString(const std::string& data, size_t& offset, std::string& value) {
    uint32_t length = 0;
    if (!ReadU32(data, offset, length)) return false;
    if (length > kHolderMaxFrameBytes || data.size() - offset < length) return false;
    value.assign(data, offset, length);
    offset += length;
    return true;
}

int ExtractFds(struct msghdr& message, std::vector<int>& out) {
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

bool SendFrameWithFd(int fd, const std::string& payload, int pass_fd,
                     std::string& error) {
    std::string frame;
    AppendU32(frame, static_cast<uint32_t>(payload.size()));
    frame.append(payload);

    struct iovec iov {};
    iov.iov_base = frame.data();
    iov.iov_len = frame.size();
    struct msghdr message {};
    message.msg_iov = &iov;
    message.msg_iovlen = 1;
    alignas(struct cmsghdr) char control[CMSG_SPACE(sizeof(int))] {};
    if (pass_fd >= 0) {
        message.msg_control = control;
        message.msg_controllen = sizeof(control);
        struct cmsghdr* cmsg = CMSG_FIRSTHDR(&message);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(cmsg), &pass_fd, sizeof(int));
    }
    size_t sent = 0;
    bool fd_sent = false;
    while (sent < frame.size()) {
        iov.iov_base = frame.data() + sent;
        iov.iov_len = frame.size() - sent;
        message.msg_iov = &iov;
        message.msg_iovlen = 1;
        if (pass_fd >= 0 && !fd_sent) {
            message.msg_control = control;
            message.msg_controllen = sizeof(control);
            struct cmsghdr* cmsg = CMSG_FIRSTHDR(&message);
            cmsg->cmsg_level = SOL_SOCKET;
            cmsg->cmsg_type = SCM_RIGHTS;
            cmsg->cmsg_len = CMSG_LEN(sizeof(int));
            memcpy(CMSG_DATA(cmsg), &pass_fd, sizeof(int));
        } else {
            message.msg_control = nullptr;
            message.msg_controllen = 0;
        }
        ssize_t count = 0;
        do {
            count = sendmsg(fd, &message, MSG_NOSIGNAL);
        } while (count < 0 && errno == EINTR);
        if (count <= 0) {
            error = ErrnoMessage("holder IPC sendmsg");
            return false;
        }
        sent += static_cast<size_t>(count);
        if (pass_fd >= 0) fd_sent = true;
    }
    return true;
}

bool ReceiveFrameWithFd(int fd, int timeout_ms, std::string& payload,
                        std::vector<int>& fds, std::string& error) {
    payload.clear();
    fds.clear();
    struct pollfd pfd {};
    pfd.fd = fd;
    pfd.events = POLLIN;
    int ready = 0;
    do {
        ready = poll(&pfd, 1, timeout_ms);
    } while (ready < 0 && errno == EINTR);
    if (ready <= 0) {
        error = ready == 0 ? "timed out waiting for space holder"
                           : std::string("poll space holder failed: ") + strerror(errno);
        return false;
    }
    char buffer[8192] {};
    struct iovec iov {};
    iov.iov_base = buffer;
    iov.iov_len = sizeof(buffer);
    struct msghdr message {};
    message.msg_iov = &iov;
    message.msg_iovlen = 1;
    alignas(struct cmsghdr) char control[CMSG_SPACE(sizeof(int) * 4)] {};
    message.msg_control = control;
    message.msg_controllen = sizeof(control);
    ssize_t count = 0;
    do {
        count = recvmsg(fd, &message, MSG_CMSG_CLOEXEC);
    } while (count < 0 && errno == EINTR);
    if (count <= 0) {
        error = count == 0 ? "space holder closed its control socket"
                           : std::string("holder IPC recvmsg failed: ") + strerror(errno);
        return false;
    }
    if (ExtractFds(message, fds) == -2) {
        error = "holder IPC control data was truncated";
        return false;
    }
    std::string raw(buffer, static_cast<size_t>(count));
    while (raw.size() < 4) {
        char extra[4] {};
        std::string read_error;
        if (!ReadExact(fd, extra, 4 - raw.size(), read_error)) {
            error = read_error;
            for (int received : fds) close(received);
            fds.clear();
            return false;
        }
        raw.append(extra, 4 - raw.size());
    }
    const auto* length_bytes = reinterpret_cast<const unsigned char*>(raw.data());
    const uint32_t length = static_cast<uint32_t>(length_bytes[0]) |
                            (static_cast<uint32_t>(length_bytes[1]) << 8) |
                            (static_cast<uint32_t>(length_bytes[2]) << 16) |
                            (static_cast<uint32_t>(length_bytes[3]) << 24);
    if (length > kHolderMaxFrameBytes) {
        error = "holder IPC frame is too large";
        for (int received : fds) close(received);
        fds.clear();
        return false;
    }
    const size_t total = 4 + static_cast<size_t>(length);
    if (raw.size() < total) {
        const size_t missing = total - raw.size();
        std::vector<char> rest(missing);
        std::string read_error;
        if (!ReadExact(fd, rest.data(), rest.size(), read_error)) {
            error = read_error;
            for (int received : fds) close(received);
            fds.clear();
            return false;
        }
        raw.append(rest.data(), rest.size());
    }
    if (raw.size() != total) {
        error = "unexpected holder IPC frame size";
        for (int received : fds) close(received);
        fds.clear();
        return false;
    }
    payload.assign(raw, 4, length);
    return true;
}

bool DecodeReply(const std::string& payload, bool& ok, std::string& detail) {
    size_t offset = 0;
    uint32_t status = 0;
    if (!ReadU32(payload, offset, status) || !ReadString(payload, offset, detail) ||
        offset != payload.size()) {
        return false;
    }
    ok = status == 0;
    return true;
}

std::string EncodeReply(bool ok, const std::string& detail) {
    std::string payload;
    AppendU32(payload, ok ? 0u : 1u);
    AppendString(payload, detail);
    return payload;
}

bool WritePipeStatus(int fd, bool ok, const std::string& detail) {
    const std::string payload = EncodeReply(ok, detail);
    std::string frame;
    AppendU32(frame, static_cast<uint32_t>(payload.size()));
    frame.append(payload);
    std::string error;
    return WriteExact(fd, frame.data(), frame.size(), error);
}

bool ReadPipeStatus(int fd, int timeout_ms, bool& ok, std::string& detail,
                    std::string& error) {
    struct pollfd pfd {};
    pfd.fd = fd;
    pfd.events = POLLIN | POLLHUP;
    int ready = 0;
    do {
        ready = poll(&pfd, 1, timeout_ms);
    } while (ready < 0 && errno == EINTR);
    if (ready <= 0) {
        error = ready == 0 ? "timed out waiting for namespace applier"
                           : std::string("poll namespace applier failed: ") + strerror(errno);
        return false;
    }
    char length_bytes[4] {};
    if (!ReadExact(fd, length_bytes, sizeof(length_bytes), error)) return false;
    const auto* bytes = reinterpret_cast<const unsigned char*>(length_bytes);
    const uint32_t length = static_cast<uint32_t>(bytes[0]) |
                            (static_cast<uint32_t>(bytes[1]) << 8) |
                            (static_cast<uint32_t>(bytes[2]) << 16) |
                            (static_cast<uint32_t>(bytes[3]) << 24);
    if (length > kHolderMaxFrameBytes) {
        error = "namespace applier reply is too large";
        return false;
    }
    std::string payload(length, '\0');
    if (length > 0 && !ReadExact(fd, payload.data(), payload.size(), error)) return false;
    if (!DecodeReply(payload, ok, detail)) {
        error = "invalid namespace applier reply";
        return false;
    }
    return true;
}

bool SendCommand(int control_fd, const std::string& payload, std::string& error) {
    return SendFrameWithFd(control_fd, payload, -1, error);
}

bool ReceiveReply(int control_fd, int timeout_ms, bool& ok, std::string& detail,
                  std::string& error) {
    std::string payload;
    std::vector<int> fds;
    if (!ReceiveFrameWithFd(control_fd, timeout_ms, payload, fds, error)) {
        for (int fd : fds) close(fd);
        return false;
    }
    for (int fd : fds) close(fd);
    if (!DecodeReply(payload, ok, detail)) {
        error = "invalid space holder reply";
        return false;
    }
    return true;
}

uint64_t InodeFromFd(int fd) {
    struct stat st {};
    if (fd < 0 || fstat(fd, &st) != 0) return 0;
    return static_cast<uint64_t>(st.st_ino);
}

bool ReadSmallFile(const std::string& path, std::string& out) {
    out.clear();
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    char buffer[512];
    while (true) {
        const ssize_t count = read(fd, buffer, sizeof(buffer));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) break;
        if (out.size() + static_cast<size_t>(count) > 4096) break;
        out.append(buffer, static_cast<size_t>(count));
    }
    close(fd);
    return !out.empty();
}

bool OpenNamespaceForPid(pid_t pid, int& out_fd, std::string& error) {
    const std::string path = "/proc/" + std::to_string(pid) + "/ns/mnt";
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        error = ErrnoMessage("open " + path);
        return false;
    }
    out_fd = fd;
    return true;
}

bool OpenZygoteMountNamespace(pid_t app_pid, int& out_fd, std::string& error) {
    out_fd = -1;
    std::string app_error;
    // The requesting process is still blocked in preAppSpecialize and has not
    // entered an app-specific namespace yet, so its current mount namespace is
    // the zygote namespace for its ABI.
    if (OpenNamespaceForPid(app_pid, out_fd, app_error)) return true;

    DIR* proc = opendir("/proc");
    if (proc == nullptr) {
        error = app_error + "; " + ErrnoMessage("opendir /proc");
        return false;
    }
    int other_fd = -1;
    while (const dirent* entry = readdir(proc)) {
        const std::string name = entry->d_name;
        if (name.empty() || name.find_first_not_of("0123456789") != std::string::npos) {
            continue;
        }
        std::string comm;
        if (!ReadSmallFile("/proc/" + name + "/comm", comm)) continue;
        while (!comm.empty() && (comm.back() == '\n' || comm.back() == '\r')) comm.pop_back();
        if (comm != "zygote" && comm != "zygote64" && comm != "zygote32") continue;
        int fd = -1;
        std::string open_error;
        if (!OpenNamespaceForPid(static_cast<pid_t>(std::strtol(name.c_str(), nullptr, 10)), fd,
                                 open_error)) {
            continue;
        }
        if (comm == "zygote64") {
            closedir(proc);
            if (other_fd >= 0) close(other_fd);
            out_fd = fd;
            return true;
        }
        if (other_fd < 0) {
            other_fd = fd;
        } else {
            close(fd);
        }
    }
    closedir(proc);
    if (other_fd >= 0) {
        out_fd = other_fd;
        return true;
    }
    error = app_error + "; no zygote mount namespace found";
    return false;
}

bool ReadProcStartTime(pid_t pid, uint64_t& out) {
    std::string stat;
    if (!ReadSmallFile("/proc/" + std::to_string(pid) + "/stat", stat)) return false;
    const size_t close_paren = stat.rfind(')');
    if (close_paren == std::string::npos) return false;
    std::istringstream stream(stat.substr(close_paren + 1));
    std::string token;
    int index = 0;
    while (stream >> token) {
        if (index == 19) {
            char* end = nullptr;
            errno = 0;
            const unsigned long long value = std::strtoull(token.c_str(), &end, 10);
            if (errno != 0 || end == token.c_str() || *end != '\0') return false;
            out = static_cast<uint64_t>(value);
            return true;
        }
        ++index;
    }
    return false;
}

bool ProcessStillMatches(pid_t pid, uint64_t start_time) {
    uint64_t current = 0;
    if (!ReadProcStartTime(pid, current)) return false;
    if (start_time == 0) return true;
    return current == start_time;
}

void RunHolderLoop(int control_fd, const std::string& data_root,
                   const std::string& space_id) {
    std::map<pid_t, uint64_t> tracked;
    bool exit_detected = false;
    MountState shared_state;

    while (true) {
        struct pollfd pfd {};
        pfd.fd = control_fd;
        pfd.events = POLLIN;
        int ready = 0;
        do {
            ready = poll(&pfd, 1, 500);
        } while (ready < 0 && errno == EINTR);
        if (ready < 0) break;
        if (ready == 0) {
            bool saw_exit = false;
            for (auto it = tracked.begin(); it != tracked.end();) {
                if (!ProcessStillMatches(it->first, it->second)) {
                    it = tracked.erase(it);
                    saw_exit = true;
                } else {
                    ++it;
                }
            }
            if (saw_exit) exit_detected = true;
            if (exit_detected && tracked.empty()) {
                std::fprintf(stderr,
                             "nsmount-holder: all tracked apps exited; destroying space %s\n",
                             space_id.c_str());
                break;
            }
            continue;
        }
        if ((pfd.revents & POLLIN) != 0) {
            std::string payload;
            std::vector<int> fds;
            std::string error;
            if (!ReceiveFrameWithFd(control_fd, 1000, payload, fds, error)) break;
            for (int fd : fds) close(fd);
            size_t offset = 0;
            uint32_t command = 0;
            if (!ReadU32(payload, offset, command)) break;
            bool ok = true;
            std::string detail;
            bool shutdown = false;

            if (command == kHolderCmdAddPid) {
                int32_t pid = 0;
                if (!ReadI32(payload, offset, pid) || pid <= 0 || offset != payload.size()) {
                    ok = false;
                    detail = "invalid add-pid command";
                } else {
                    uint64_t start_time = 0;
                    ReadProcStartTime(static_cast<pid_t>(pid), start_time);
                    tracked[static_cast<pid_t>(pid)] = start_time;
                }
            } else if (command == kHolderCmdPrepareTmpfs) {
                if (offset != payload.size()) {
                    ok = false;
                    detail = "invalid prepare-tmpfs command";
                } else {
                    std::string config_text;
                    const std::string config_path =
                        data_root + "/spaces/" + space_id + "/mounts.conf";
                    std::vector<MountSpec> specs;
                    if (!ReadConfigFile(config_path, config_text, detail, true)) {
                        ok = false;
                    } else if (!ParseMountsConf(config_text, specs, detail)) {
                        detail = space_id + "/mounts.conf: " + detail;
                        ok = false;
                    } else if (!PrepareSharedTmpfsMounts(space_id, specs, shared_state,
                                                         detail)) {
                        ok = false;
                    }
                }
            } else if (command == kHolderCmdShutdown) {
                shutdown = true;
            } else {
                ok = false;
                detail = "unknown holder command";
            }

            std::string send_error;
            if (!SendFrameWithFd(control_fd, EncodeReply(ok, detail), -1, send_error)) break;
            if (shutdown) break;
        }
        if ((pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) != 0) break;
    }
}

}  // namespace

NamespaceManager::NamespaceManager(NamespaceManagerConfig config)
    : config_(std::move(config)) {}

NamespaceManager::~NamespaceManager() { Shutdown(); }

bool NamespaceManager::EnsureLayout(std::string& error) {
    if (!EnsureDirectoryTree(config_.data_root, 0700, error)) return false;
    if (!EnsureDirectoryTree(config_.data_root + "/spaces", 0700, error)) return false;
    if (!CreateOrValidateFile(config_.data_root, "apps.conf", error)) return false;
    return true;
}

bool NamespaceManager::ReadMappings(std::vector<AppMapping>& out, std::string& error) {
    std::string text;
    if (!ReadConfigFile(config_.data_root + "/apps.conf", text, error, true)) return false;
    return ParseAppsConf(text, out, error);
}

bool NamespaceManager::ResolvePackage(const std::string& package_name,
                                      std::string& out_space, bool& found,
                                      std::string& error) {
    found = false;
    out_space.clear();
    std::vector<AppMapping> mappings;
    if (!ReadMappings(mappings, error)) return false;
    found = LookupAppSpace(mappings, package_name, out_space);
    return true;
}

bool NamespaceManager::StartHolder(const std::string& space_id, int32_t app_pid,
                                   Holder& out_holder, std::string& error) {
    const std::string config_path =
        config_.data_root + "/spaces/" + space_id + "/mounts.conf";
    std::string config_text;
    if (!ReadConfigFile(config_path, config_text, error, true)) return false;
    std::vector<MountSpec> specs;
    if (!ParseMountsConf(config_text, specs, error)) {
        error = space_id + "/mounts.conf: " + error;
        return false;
    }

    int base_namespace_fd = -1;
    if (!OpenZygoteMountNamespace(app_pid, base_namespace_fd, error)) return false;

    int control_pair[2] = {-1, -1};
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, control_pair) != 0) {
        error = ErrnoMessage("create holder control socket");
        close(base_namespace_fd);
        return false;
    }

    const pid_t pid = fork();
    if (pid < 0) {
        error = ErrnoMessage("fork space holder");
        close(base_namespace_fd);
        close(control_pair[0]);
        close(control_pair[1]);
        return false;
    }
    if (pid == 0) {
        int control_fd = control_pair[1];
        int base_fd = base_namespace_fd;
        close(control_pair[0]);
        EnsureFdAtLeast3(control_fd);
        EnsureFdAtLeast3(base_fd);
        CloseExtraFds(control_fd, base_fd);

        prctl(PR_SET_NAME, "nsmount-holder", 0, 0, 0);
        prctl(PR_SET_PDEATHSIG, SIGTERM, 0, 0, 0);
        if (getppid() == 1) _exit(1);

        std::string holder_error;
        bool ok = true;
        if (setns(base_fd, CLONE_NEWNS) != 0) {
            holder_error = ErrnoMessage("setns zygote mount namespace");
            ok = false;
        }
        close(base_fd);
        if (ok) ok = InitializeSharedNamespace(holder_error);
        int namespace_fd = -1;
        if (ok) {
            namespace_fd = open("/proc/self/ns/mnt", O_RDONLY | O_CLOEXEC);
            if (namespace_fd < 0) {
                holder_error = ErrnoMessage("open space mount namespace");
                ok = false;
            }
        }
        std::string send_error;
        if (!SendFrameWithFd(control_fd, EncodeReply(ok, holder_error),
                             ok ? namespace_fd : -1, send_error)) {
            _exit(1);
        }
        if (namespace_fd >= 0) close(namespace_fd);
        if (!ok) _exit(1);
        std::fprintf(stderr, "nsmount-holder: space %s ready (pid=%d)\n",
                     space_id.c_str(), static_cast<int>(getpid()));
        RunHolderLoop(control_fd, config_.data_root, space_id);
        close(control_fd);
        _exit(0);
    }

    close(base_namespace_fd);
    close(control_pair[1]);
    std::string payload;
    std::vector<int> fds;
    if (!ReceiveFrameWithFd(control_pair[0], config_.holder_start_timeout_ms,
                            payload, fds, error)) {
        for (int fd : fds) close(fd);
        close(control_pair[0]);
        kill(pid, SIGTERM);
        int status = 0;
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        error = "space '" + space_id + "': " + error;
        return false;
    }
    bool ok = false;
    std::string detail;
    if (!DecodeReply(payload, ok, detail)) {
        error = "space '" + space_id + "': invalid holder startup reply";
        ok = false;
    } else if (!ok) {
        error = "space '" + space_id + "': " + detail;
    } else if (fds.empty()) {
        error = "space '" + space_id + "': holder did not report a namespace FD";
        ok = false;
    }
    if (!ok) {
        for (int fd : fds) close(fd);
        close(control_pair[0]);
        kill(pid, SIGTERM);
        int status = 0;
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        return false;
    }
    for (size_t i = 1; i < fds.size(); ++i) close(fds[i]);

    Holder holder;
    holder.pid = pid;
    holder.control_fd = control_pair[0];
    holder.namespace_fd = fds[0];
    holder.namespace_inode = InodeFromFd(fds[0]);
    holder.space_id = space_id;
    if (holder.namespace_inode == 0) {
        close(holder.control_fd);
        close(holder.namespace_fd);
        kill(pid, SIGTERM);
        int status = 0;
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        error = "cannot inspect space holder namespace for '" + space_id + "'";
        return false;
    }
    out_holder = holder;
    return true;
}

bool NamespaceManager::EnsureHolder(const std::string& space_id, int32_t app_pid,
                                    std::string& error) {
    ReapDeadHolders();
    auto it = holders_.find(space_id);
    if (it != holders_.end()) return true;
    Holder holder;
    if (!StartHolder(space_id, app_pid, holder, error)) return false;
    holders_[space_id] = holder;
    return true;
}

bool NamespaceManager::AddTrackedPid(int control_fd, int32_t app_pid,
                                     std::string& error) {
    std::string payload;
    AppendU32(payload, kHolderCmdAddPid);
    AppendI32(payload, app_pid);
    if (!SendCommand(control_fd, payload, error)) return false;
    bool ok = false;
    std::string detail;
    if (!ReceiveReply(control_fd, config_.holder_apply_timeout_ms, ok, detail, error)) {
        return false;
    }
    if (!ok) {
        error = detail.empty() ? "space holder rejected app pid" : detail;
        return false;
    }
    return true;
}

bool NamespaceManager::PrepareOnHolder(int control_fd, std::string& error) {
    std::string payload;
    AppendU32(payload, kHolderCmdPrepareTmpfs);
    if (!SendCommand(control_fd, payload, error)) return false;
    bool ok = false;
    std::string detail;
    if (!ReceiveReply(control_fd, config_.holder_apply_timeout_ms, ok, detail, error)) {
        return false;
    }
    if (!ok) {
        error = detail.empty() ? "space holder tmpfs preparation failed" : detail;
        return false;
    }
    return true;
}

bool NamespaceManager::AcquireSpace(const std::string& space_id,
                                    const AppAccessHint& access_hint,
                                    int32_t app_pid, int& out_namespace_fd,
                                    std::string& error) {
    (void)access_hint;
    out_namespace_fd = -1;
    if (!IsValidSpaceId(space_id)) {
        error = "invalid space id";
        return false;
    }
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (!EnsureHolder(space_id, app_pid, error)) return false;
        auto it = holders_.find(space_id);
        if (it == holders_.end()) {
            error = "space holder disappeared";
            return false;
        }
        std::string add_error;
        if (!AddTrackedPid(it->second.control_fd, app_pid, add_error)) {
            RetireHolder(space_id);
            if (attempt == 0) continue;
            error = add_error;
            return false;
        }
        const int fd = fcntl(it->second.namespace_fd, F_DUPFD_CLOEXEC, 3);
        if (fd < 0) {
            error = ErrnoMessage("duplicate space namespace FD");
            return false;
        }
        out_namespace_fd = fd;
        return true;
    }
    error = "cannot register app with space holder";
    return false;
}

bool NamespaceManager::ApplyToNamespace(const std::string& space_id,
                                        const AppAccessHint& access_hint,
                                        int app_mount_ns_fd, std::string& error) {
    if (!IsValidSpaceId(space_id)) {
        error = "invalid space id";
        return false;
    }
    if (app_mount_ns_fd < 0) {
        error = "missing final app mount namespace FD";
        return false;
    }
    ReapDeadHolders();
    auto it = holders_.find(space_id);
    if (it == holders_.end()) {
        error = "space holder is not running for space '" + space_id + "'";
        return false;
    }
    if (!PrepareOnHolder(it->second.control_fd, error)) return false;

    const std::string config_path =
        config_.data_root + "/spaces/" + space_id + "/mounts.conf";
    std::string config_text;
    if (!ReadConfigFile(config_path, config_text, error, true)) return false;
    std::vector<MountSpec> specs;
    if (!ParseMountsConf(config_text, specs, error)) {
        error = space_id + "/mounts.conf: " + error;
        return false;
    }

    int status_pipe[2] = {-1, -1};
    if (pipe2(status_pipe, O_CLOEXEC) != 0) {
        error = ErrnoMessage("create namespace applier pipe");
        return false;
    }
    const pid_t pid = fork();
    if (pid < 0) {
        error = ErrnoMessage("fork namespace applier");
        close(status_pipe[0]);
        close(status_pipe[1]);
        return false;
    }
    if (pid == 0) {
        close(status_pipe[0]);
        int status_fd = status_pipe[1];
        int namespace_fd = app_mount_ns_fd;
        EnsureFdAtLeast3(status_fd);
        EnsureFdAtLeast3(namespace_fd);
        CloseExtraFds(status_fd, namespace_fd);

        prctl(PR_SET_NAME, "nsmount-applier", 0, 0, 0);
        prctl(PR_SET_PDEATHSIG, SIGTERM, 0, 0, 0);
        if (getppid() == 1) _exit(1);

        std::string applier_error;
        bool ok = true;
        if (setns(namespace_fd, CLONE_NEWNS) != 0) {
            applier_error = ErrnoMessage("setns final app mount namespace");
            ok = false;
        } else {
            struct stat fd_st {};
            struct stat current_st {};
            if (fstat(namespace_fd, &fd_st) != 0 ||
                stat("/proc/self/ns/mnt", &current_st) != 0 ||
                fd_st.st_ino != current_st.st_ino) {
                applier_error = "joined mount namespace does not match supplied FD";
                ok = false;
            } else {
                std::fprintf(stderr,
                             "nsmount-applier: applying space %s in final namespace "
                             "inode=%llu for %s\n",
                             space_id.c_str(),
                             static_cast<unsigned long long>(fd_st.st_ino),
                             access_hint.package_name.c_str());
                MountState state;
                ok = ApplyMounts(config_.data_root, space_id, specs, access_hint,
                                 state, applier_error);
            }
        }
        close(namespace_fd);
        WritePipeStatus(status_fd, ok, applier_error);
        close(status_fd);
        _exit(ok ? 0 : 1);
    }

    close(status_pipe[1]);
    bool ok = false;
    std::string detail;
    const bool applied = ReadPipeStatus(status_pipe[0], config_.holder_apply_timeout_ms,
                                        ok, detail, error);
    close(status_pipe[0]);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    if (!applied) {
        error = "space '" + space_id + "': " + error;
        return false;
    }
    if (!ok) {
        error = "space '" + space_id + "': " +
                (detail.empty() ? "namespace applier failed" : detail);
        return false;
    }
    return true;
}

void NamespaceManager::DropHolder(std::map<std::string, Holder>::iterator it) {
    if (it->second.control_fd >= 0) close(it->second.control_fd);
    if (it->second.namespace_fd >= 0) close(it->second.namespace_fd);
    holders_.erase(it);
}

void NamespaceManager::RetireHolder(const std::string& space_id) {
    auto it = holders_.find(space_id);
    if (it == holders_.end()) return;
    const Holder holder = it->second;
    DropHolder(it);
    if (holder.pid <= 0) return;
    kill(holder.pid, SIGTERM);
    for (int i = 0; i < 100; ++i) {
        int status = 0;
        const pid_t result = waitpid(holder.pid, &status, WNOHANG);
        if (result == holder.pid || (result < 0 && errno == ECHILD)) return;
        usleep(10000);
    }
    kill(holder.pid, SIGKILL);
    int status = 0;
    while (waitpid(holder.pid, &status, 0) < 0 && errno == EINTR) {}
}

void NamespaceManager::ReapDeadHolders() {
    for (auto it = holders_.begin(); it != holders_.end();) {
        int status = 0;
        const pid_t result = waitpid(it->second.pid, &status, WNOHANG);
        if (result == it->second.pid || (result < 0 && errno == ECHILD)) {
            std::fprintf(stderr, "nsmount-daemon: space holder for %s exited\n",
                         it->second.space_id.c_str());
            if (it->second.control_fd >= 0) close(it->second.control_fd);
            if (it->second.namespace_fd >= 0) close(it->second.namespace_fd);
            it = holders_.erase(it);
        } else {
            ++it;
        }
    }
}

void NamespaceManager::Shutdown() {
    std::vector<std::string> keys;
    keys.reserve(holders_.size());
    for (const auto& pair : holders_) keys.push_back(pair.first);
    for (const auto& key : keys) RetireHolder(key);
}

}  // namespace nsmount
