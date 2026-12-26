// SPDX-License-Identifier: Apache-2.0
#include "namespace_manager.h"

#include "mount_engine.h"
#include "nsmount_ipc.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <utility>
#include <vector>

namespace nsmount {
namespace {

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

void CloseExtraFds(int keep_a, int keep_b, int keep_c) {
    const long max_fd = sysconf(_SC_OPEN_MAX);
    const long limit = max_fd > 0 && max_fd < 65536 ? max_fd : 65536;
    for (long fd = 3; fd < limit; ++fd) {
        const int raw = static_cast<int>(fd);
        if (raw != keep_a && raw != keep_b && raw != keep_c) close(raw);
    }
}

uint64_t NamespaceInode(pid_t pid) {
    struct stat st {};
    const std::string path = "/proc/" + std::to_string(pid) + "/ns/mnt";
    if (stat(path.c_str(), &st) != 0) return 0;
    return static_cast<uint64_t>(st.st_ino);
}

std::string FormatHolderKey(const std::string& space_id, const std::string& package_name,
                            int32_t uid) {
    return space_id + "\x1f" + package_name + "\x1f" + std::to_string(uid);
}

bool ReadHolderStatus(int fd, int timeout_ms, std::string& error) {
    struct pollfd pfd {};
    pfd.fd = fd;
    pfd.events = POLLIN | POLLHUP;
    int ready = 0;
    do {
        ready = poll(&pfd, 1, timeout_ms);
    } while (ready < 0 && errno == EINTR);
    if (ready <= 0) {
        error = ready == 0 ? "timed out waiting for namespace holder"
                           : std::string("poll namespace holder failed: ") + strerror(errno);
        return false;
    }
    uint32_t status = 1;
    uint32_t length = 0;
    std::string read_error;
    if (!ReadExact(fd, &status, sizeof(status), read_error) ||
        !ReadExact(fd, &length, sizeof(length), read_error)) {
        error = "namespace holder exited before reporting status: " + read_error;
        return false;
    }
    if (length > 65536) {
        error = "namespace holder returned an oversized error";
        return false;
    }
    std::string detail(length, '\0');
    if (length > 0 && !ReadExact(fd, detail.data(), detail.size(), read_error)) {
        error = "cannot read namespace holder error: " + read_error;
        return false;
    }
    if (status != 0) {
        error = detail.empty() ? "namespace holder failed" : detail;
        return false;
    }
    return true;
}

bool WriteHolderStatus(int fd, bool ok, const std::string& detail) {
    const uint32_t status = ok ? 0 : 1;
    const uint32_t length = static_cast<uint32_t>(detail.size());
    std::string payload;
    payload.append(reinterpret_cast<const char*>(&status), sizeof(status));
    payload.append(reinterpret_cast<const char*>(&length), sizeof(length));
    payload.append(detail);
    std::string error;
    return WriteExact(fd, payload.data(), payload.size(), error);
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

bool NamespaceManager::StatMountsConfig(const std::string& space_id,
                                        ConfigSignature& out, std::string& error) {
    const std::string path = config_.data_root + "/spaces/" + space_id + "/mounts.conf";
    const int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) {
        error = ErrnoMessage("open " + path);
        return false;
    }
    struct stat st {};
    const bool ok = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
                    st.st_uid == geteuid() && (st.st_mode & 0022) == 0;
    close(fd);
    if (!ok) {
        error = "mounts.conf is not a safe root-owned regular file: " + path;
        return false;
    }
    out.size = st.st_size;
    out.mtime_sec = static_cast<int64_t>(st.st_mtim.tv_sec);
    out.mtime_nsec = static_cast<int64_t>(st.st_mtim.tv_nsec);
    return true;
}

bool NamespaceManager::HolderAlive(const Holder& holder) {
    if (holder.pid <= 0) return false;
    int status = 0;
    const pid_t result = waitpid(holder.pid, &status, WNOHANG);
    if (result == 0) return true;
    return false;
}

std::string NamespaceManager::HolderKey(const std::string& space_id,
                                         const AppAccessHint& access_hint) {
    return FormatHolderKey(space_id, access_hint.package_name, access_hint.uid);
}

uint64_t NamespaceManager::AppNamespaceInode(int app_mount_ns_fd) {
    if (app_mount_ns_fd < 0) return 0;
    struct stat st {};
    if (fstat(app_mount_ns_fd, &st) != 0) return 0;
    return static_cast<uint64_t>(st.st_ino);
}

void NamespaceManager::RetireHolder(const std::string& holder_key) {
    auto it = holders_.find(holder_key);
    if (it == holders_.end()) return;
    Holder holder = it->second;
    holders_.erase(it);
    if (holder.lifecycle_write_fd >= 0) {
        close(holder.lifecycle_write_fd);
    }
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

void NamespaceManager::RetireHoldersForSpace(const std::string& space_id) {
    std::vector<std::string> keys;
    for (const auto& pair : holders_) {
        if (pair.second.space_id == space_id) keys.push_back(pair.first);
    }
    for (const auto& key : keys) RetireHolder(key);
}

bool NamespaceManager::StartHolder(const std::string& space_id,
                                   const ConfigSignature& signature,
                                   const AppAccessHint& access_hint,
                                   int app_mount_ns_fd,
                                   uint64_t app_namespace_inode,
                                   std::string& out_holder_key,
                                   std::string& error) {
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
    int lifecycle_pipe[2] = {-1, -1};
    if (pipe2(status_pipe, O_CLOEXEC) != 0 || pipe2(lifecycle_pipe, O_CLOEXEC) != 0) {
        error = ErrnoMessage("create holder pipes");
        if (status_pipe[0] >= 0) close(status_pipe[0]);
        if (status_pipe[1] >= 0) close(status_pipe[1]);
        if (lifecycle_pipe[0] >= 0) close(lifecycle_pipe[0]);
        if (lifecycle_pipe[1] >= 0) close(lifecycle_pipe[1]);
        return false;
    }

    const pid_t pid = fork();
    if (pid < 0) {
        error = ErrnoMessage("fork namespace holder");
        close(status_pipe[0]);
        close(status_pipe[1]);
        close(lifecycle_pipe[0]);
        close(lifecycle_pipe[1]);
        return false;
    }
    if (pid == 0) {
        // Keep the status write end, lifecycle read end, and (when supplied)
        // the requesting app's mount-namespace FD. The descriptors are not
        // assumed to be any particular number; every other inherited daemon
        // descriptor is closed so a dead daemon cannot keep its listening
        // socket alive.
        int status_fd = status_pipe[1];
        int lifecycle_fd = lifecycle_pipe[0];
        close(status_pipe[0]);
        close(lifecycle_pipe[1]);
        if (status_fd < 3) {
            const int moved = fcntl(status_fd, F_DUPFD_CLOEXEC, 3);
            if (moved >= 0) {
                close(status_fd);
                status_fd = moved;
            }
        }
        if (lifecycle_fd < 3) {
            const int moved = fcntl(lifecycle_fd, F_DUPFD_CLOEXEC, 3);
            if (moved >= 0) {
                close(lifecycle_fd);
                lifecycle_fd = moved;
            }
        }
        CloseExtraFds(status_fd, lifecycle_fd, app_mount_ns_fd);

        prctl(PR_SET_NAME, "nsmount-holder", 0, 0, 0);
        prctl(PR_SET_PDEATHSIG, SIGTERM, 0, 0, 0);
        if (getppid() == 1) _exit(1);

        std::string holder_error;
        bool ok = true;
        if (app_mount_ns_fd >= 0) {
            // Enter the requesting app's current mount view first. unshare()
            // then clones that view instead of the daemon's long-lived mount
            // tree. The app keeps its original namespace; only this holder
            // gets the modified clone.
            if (setns(app_mount_ns_fd, CLONE_NEWNS) != 0) {
                holder_error = ErrnoMessage("setns requesting app mount namespace");
                ok = false;
            } else {
                std::fprintf(stderr,
                             "nsmount-holder: cloned requester mount namespace for %s\n",
                             access_hint.package_name.c_str());
            }
            close(app_mount_ns_fd);
        } else {
            std::fprintf(stderr,
                         "nsmount-holder: requester mount namespace unavailable; "
                         "using daemon view for %s\n",
                         access_hint.package_name.c_str());
        }
        if (ok) ok = InitializePrivateNamespace(holder_error);
        if (ok) {
            ok = ApplyMounts(config_.data_root, space_id, specs, access_hint, holder_error);
        }
        WriteHolderStatus(status_fd, ok, holder_error);
        close(status_fd);
        if (!ok) {
            close(lifecycle_fd);
            _exit(1);
        }
        char byte = 0;
        while (read(lifecycle_fd, &byte, 1) > 0) {}
        close(lifecycle_fd);
        _exit(0);
    }

    close(status_pipe[1]);
    close(lifecycle_pipe[0]);
    std::string holder_error;
    const bool started = ReadHolderStatus(status_pipe[0], config_.holder_start_timeout_ms,
                                          holder_error);
    close(status_pipe[0]);
    if (!started) {
        close(lifecycle_pipe[1]);
        kill(pid, SIGTERM);
        int status = 0;
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        error = "space '" + space_id + "': " + holder_error;
        return false;
    }

    Holder holder;
    holder.pid = pid;
    holder.lifecycle_write_fd = lifecycle_pipe[1];
    holder.signature = signature;
    holder.namespace_inode = NamespaceInode(pid);
    holder.space_id = space_id;
    holder.package_name = access_hint.package_name;
    holder.uid = access_hint.uid;
    holder.app_namespace_inode = app_namespace_inode;
    if (holder.namespace_inode == 0) {
        close(lifecycle_pipe[1]);
        kill(pid, SIGTERM);
        int status = 0;
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        error = "cannot inspect namespace holder for space '" + space_id + "'";
        return false;
    }
    out_holder_key = HolderKey(space_id, access_hint);
    holders_[out_holder_key] = holder;
    return true;
}

bool NamespaceManager::EnsureHolder(const std::string& space_id,
                                    const AppAccessHint& access_hint,
                                    int app_mount_ns_fd,
                                    uint64_t app_namespace_inode,
                                    std::string& out_holder_key,
                                    std::string& error) {
    ConfigSignature signature;
    if (!StatMountsConfig(space_id, signature, error)) return false;
    out_holder_key = HolderKey(space_id, access_hint);
    auto it = holders_.find(out_holder_key);
    if (it != holders_.end()) {
        const bool same_app_namespace =
            app_namespace_inode == 0 || it->second.app_namespace_inode == 0 ||
            it->second.app_namespace_inode == app_namespace_inode;
        if (it->second.signature == signature && same_app_namespace &&
            HolderAlive(it->second)) {
            return true;
        }
        RetireHolder(out_holder_key);
    }
    // A mounts.conf change invalidates every app-specific holder for this
    // space, not just the holder owned by the current requester. Collect the
    // keys first: RetireHolder() erases from holders_ and must not run while a
    // range-for iterator into the same map is alive.
    bool has_stale_holder = false;
    for (const auto& pair : holders_) {
        if (pair.second.space_id == space_id && !(pair.second.signature == signature)) {
            has_stale_holder = true;
            break;
        }
    }
    if (has_stale_holder) RetireHoldersForSpace(space_id);
    return StartHolder(space_id, signature, access_hint, app_mount_ns_fd,
                       app_namespace_inode, out_holder_key, error);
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
        if (status_fd < 3) {
            const int moved = fcntl(status_fd, F_DUPFD_CLOEXEC, 3);
            if (moved >= 0) {
                close(status_fd);
                status_fd = moved;
            }
        }
        // Only the status pipe and the supplied namespace FD must survive.
        // Closing the daemon's listener and lock descriptors here also avoids
        // keeping daemon resources alive while the helper runs.
        CloseExtraFds(status_fd, app_mount_ns_fd, -1);

        prctl(PR_SET_NAME, "nsmount-applier", 0, 0, 0);
        prctl(PR_SET_PDEATHSIG, SIGTERM, 0, 0, 0);
        if (getppid() == 1) _exit(1);

        std::string applier_error;
        bool ok = true;
        if (setns(app_mount_ns_fd, CLONE_NEWNS) != 0) {
            applier_error = ErrnoMessage("setns final app mount namespace");
            ok = false;
        } else {
            // Do not unshare here. The app's final namespace must be the one
            // receiving the mounts; a second unshare would only modify a
            // private clone and leave the target app unchanged.
            struct stat fd_st {};
            struct stat current_st {};
            if (fstat(app_mount_ns_fd, &fd_st) != 0 ||
                stat("/proc/self/ns/mnt", &current_st) != 0 ||
                fd_st.st_ino != current_st.st_ino) {
                applier_error = "joined mount namespace does not match supplied FD";
                ok = false;
            } else {
                std::fprintf(stderr,
                             "nsmount-applier: applying space %s to final namespace "
                             "inode=%llu for %s\n",
                             space_id.c_str(),
                             static_cast<unsigned long long>(fd_st.st_ino),
                             access_hint.package_name.c_str());
                ok = ApplyMounts(config_.data_root, space_id, specs, access_hint,
                                 applier_error);
            }
        }
        close(app_mount_ns_fd);
        WriteHolderStatus(status_fd, ok, applier_error);
        close(status_fd);
        _exit(ok ? 0 : 1);
    }

    close(status_pipe[1]);
    std::string applier_error;
    const bool applied = ReadHolderStatus(status_pipe[0],
                                          config_.holder_start_timeout_ms,
                                          applier_error);
    close(status_pipe[0]);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    if (!applied) {
        error = "space '" + space_id + "': " + applier_error;
        return false;
    }
    return true;
}

bool NamespaceManager::GetNamespace(const std::string& space_id,
                                    const AppAccessHint& access_hint,
                                    int app_mount_ns_fd, int& out_fd,
                                    std::string& error) {
    out_fd = -1;
    if (!IsValidSpaceId(space_id)) {
        error = "invalid space id";
        return false;
    }
    const uint64_t app_namespace_inode = AppNamespaceInode(app_mount_ns_fd);
    std::string holder_key;
    if (!EnsureHolder(space_id, access_hint, app_mount_ns_fd, app_namespace_inode,
                      holder_key, error)) {
        return false;
    }
    auto it = holders_.find(holder_key);
    if (it == holders_.end()) {
        error = "namespace holder disappeared";
        return false;
    }
    const std::string path = "/proc/" + std::to_string(it->second.pid) + "/ns/mnt";
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        error = ErrnoMessage("open held mount namespace");
        RetireHolder(holder_key);
        return false;
    }
    struct stat st {};
    if (fstat(fd, &st) != 0 ||
        static_cast<uint64_t>(st.st_ino) != it->second.namespace_inode) {
        close(fd);
        error = "namespace holder identity changed unexpectedly";
        RetireHolder(holder_key);
        return false;
    }
    out_fd = fd;
    return true;
}

void NamespaceManager::Shutdown() {
    std::vector<std::string> holder_keys;
    holder_keys.reserve(holders_.size());
    for (const auto& pair : holders_) holder_keys.push_back(pair.first);
    for (const auto& key : holder_keys) RetireHolder(key);
}

}  // namespace nsmount
