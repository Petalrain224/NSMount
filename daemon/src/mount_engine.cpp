// SPDX-License-Identifier: Apache-2.0
#include "mount_engine.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <grp.h>
#include <signal.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <set>
#include <sstream>
#include <utility>
#include <vector>

namespace nsmount {
namespace {

std::string ErrnoMessage(const std::string& what) {
    return what + ": " + strerror(errno);
}

bool HasDotDot(const std::string& path) {
    size_t start = 0;
    while (start < path.size()) {
        const size_t slash = path.find('/', start);
        const std::string part = path.substr(
            start, slash == std::string::npos ? std::string::npos : slash - start);
        if (part == "..") return true;
        if (slash == std::string::npos) break;
        start = slash + 1;
    }
    return false;
}

bool EnsureMountTarget(const std::string& path, bool directory, std::string& error) {
    if (!IsSafeAbsolutePath(path) || HasDotDot(path)) {
        error = "unsafe mount target path";
        return false;
    }
    int parent = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (parent < 0) {
        error = ErrnoMessage("open /");
        return false;
    }
    size_t start = 1;
    while (start <= path.size()) {
        const size_t slash = path.find('/', start);
        const std::string part = path.substr(
            start, slash == std::string::npos ? std::string::npos : slash - start);
        if (part.empty()) {
            close(parent);
            error = "empty path component";
            return false;
        }
        const bool last = slash == std::string::npos;
        if (last) {
            struct stat st {};
            if (fstatat(parent, part.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0) {
                if (S_ISLNK(st.st_mode)) {
                    close(parent);
                    error = "mount target contains a symlink: " + path;
                    return false;
                }
                if (directory != S_ISDIR(st.st_mode)) {
                    close(parent);
                    error = directory ? "mount target is not a directory: " + path
                                      : "bind file target is a directory: " + path;
                    return false;
                }
                close(parent);
                return true;
            }
            if (errno != ENOENT) {
                error = ErrnoMessage("stat mount target");
                close(parent);
                return false;
            }
            if (directory) {
                if (mkdirat(parent, part.c_str(), 0755) != 0) {
                    error = ErrnoMessage("mkdir mount target");
                    close(parent);
                    return false;
                }
            } else {
                const int file = openat(parent, part.c_str(),
                                        O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
                                        0600);
                if (file < 0) {
                    error = ErrnoMessage("create bind file target");
                    close(parent);
                    return false;
                }
                close(file);
            }
            close(parent);
            return true;
        }
        // Follow intermediate symlinks such as /data/data -> /data/user/0.
        // The final target component is still checked with AT_SYMLINK_NOFOLLOW
        // and is never accepted if it is itself a symlink.
        const int next = openat(parent, part.c_str(),
                                O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        close(parent);
        parent = next;
        if (parent < 0) {
            error = ErrnoMessage("open mount target parent");
            return false;
        }
        start = slash + 1;
    }
    close(parent);
    error = "invalid mount target";
    return false;
}

void TrimTrailingNuls(std::string& value) {
    while (!value.empty() && value.back() == '\0') value.pop_back();
}

bool ReadSelinuxContext(const std::string& path, std::string& out) {
    char value[512] {};
    const ssize_t length = getxattr(path.c_str(), "security.selinux", value, sizeof(value));
    if (length <= 0 || static_cast<size_t>(length) >= sizeof(value)) return false;
    out.assign(value, static_cast<size_t>(length));
    // getxattr() for security.selinux commonly includes the terminating NUL
    // in the returned length. fsetxattr() expects the label without it.
    TrimTrailingNuls(out);
    return !out.empty();
}

bool ApplyOneAccess(int fd, const struct stat& st, const AccessProfile& profile,
                    const MountSpec& spec, std::string& error) {
    const bool use_profile = spec.copy_app_access;
    uid_t uid = static_cast<uid_t>(st.st_uid);
    gid_t gid = static_cast<gid_t>(st.st_gid);
    mode_t mode = st.st_mode & 07777;
    if (use_profile) {
        uid = profile.uid;
        gid = profile.gid;
        mode = spec.has_mode ? static_cast<mode_t>(spec.mode) : 0770;
    }
    if (spec.has_uid) uid = static_cast<uid_t>(spec.uid);
    if (spec.has_gid) gid = static_cast<gid_t>(spec.gid);
    if (spec.has_mode) mode = static_cast<mode_t>(spec.mode);

    if ((use_profile || spec.has_uid || spec.has_gid) &&
        fchown(fd, uid, gid) != 0 && errno != EPERM) {
        error = ErrnoMessage("chown mounted tree");
        return false;
    }
    if ((use_profile || spec.has_mode) && fchmod(fd, mode) != 0) {
        error = ErrnoMessage("chmod mounted tree");
        return false;
    }

    std::string context;
    if (spec.selinux_context == "auto" || spec.selinux_context == "app" || use_profile) {
        if (!profile.selinux_context.empty()) context = profile.selinux_context;
    } else if (!spec.selinux_context.empty()) {
        context = spec.selinux_context;
    }
    TrimTrailingNuls(context);
    if (!context.empty()) {
        char existing[512] {};
        const ssize_t existing_length =
            fgetxattr(fd, "security.selinux", existing, sizeof(existing));
        std::string current_context;
        if (existing_length > 0 &&
            static_cast<size_t>(existing_length) <= sizeof(existing)) {
            current_context.assign(existing, static_cast<size_t>(existing_length));
            TrimTrailingNuls(current_context);
        }
        // Avoid a privileged xattr write when the mounted source already has
        // the requested app-file label. This is the common case for sources
        // and targets inside the app's own data directory.
        if (current_context != context &&
            fsetxattr(fd, "security.selinux", context.data(), context.size(), 0) != 0 &&
            errno != ENOTSUP && errno != EOPNOTSUPP) {
            error = ErrnoMessage("set SELinux context on mounted tree");
            return false;
        }
    }
    return true;
}

bool ApplyAccessTree(const std::string& path, const AccessProfile& profile,
                     const MountSpec& spec, std::string& error) {
    struct stat root_st {};
    if (lstat(path.c_str(), &root_st) != 0) {
        error = ErrnoMessage("stat mounted target");
        return false;
    }
    if (S_ISLNK(root_st.st_mode)) return true;

    size_t remaining = 10000;
    const auto recurse = [&](const auto& self, const std::string& current,
                             const struct stat& st, unsigned depth) -> bool {
        if (depth > 64 || remaining == 0) {
            error = "access tree exceeds traversal limit";
            return false;
        }
        --remaining;
        const int fd = open(current.c_str(),
                            (S_ISDIR(st.st_mode) ? O_RDONLY | O_DIRECTORY : O_RDONLY | O_NONBLOCK) |
                                O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) {
            error = ErrnoMessage("open mounted tree entry");
            return false;
        }
        const bool applied = ApplyOneAccess(fd, st, profile, spec, error);
        if (!applied || !S_ISDIR(st.st_mode)) {
            close(fd);
            return applied;
        }
        DIR* dir = fdopendir(fd);
        if (dir == nullptr) {
            close(fd);
            error = ErrnoMessage("open mounted directory");
            return false;
        }
        bool ok = true;
        while (const dirent* entry = readdir(dir)) {
            if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
            struct stat child {};
            if (fstatat(dirfd(dir), entry->d_name, &child, AT_SYMLINK_NOFOLLOW) != 0) {
                error = ErrnoMessage("stat mounted child");
                ok = false;
                break;
            }
            if (S_ISLNK(child.st_mode)) continue;
            if (child.st_dev != st.st_dev) {
                error = "mounted tree crosses a filesystem boundary";
                ok = false;
                break;
            }
            const std::string child_path = current + "/" + entry->d_name;
            if (!self(self, child_path, child, depth + 1)) {
                ok = false;
                break;
            }
        }
        closedir(dir);
        return ok;
    };
    return recurse(recurse, path, root_st, 0);
}

bool VerifyBindMount(const MountSpec& spec, const struct stat& source_st,
                     std::string& error) {
    struct stat target_st {};
    if (stat(spec.target.c_str(), &target_st) != 0) {
        error = ErrnoMessage("stat bind mount target " + spec.target);
        return false;
    }
    if (source_st.st_dev != target_st.st_dev || source_st.st_ino != target_st.st_ino) {
        std::fprintf(stderr,
                     "nsmount-holder: bind mount identity mismatch %s -> %s "
                     "(source dev=%llu ino=%llu, target dev=%llu ino=%llu)\n",
                     spec.source.c_str(), spec.target.c_str(),
                     static_cast<unsigned long long>(source_st.st_dev),
                     static_cast<unsigned long long>(source_st.st_ino),
                     static_cast<unsigned long long>(target_st.st_dev),
                     static_cast<unsigned long long>(target_st.st_ino));
        error = "bind mount did not become visible at target " + spec.target;
        return false;
    }
    return true;
}

bool MountBind(const MountSpec& spec, const struct stat& source_st, std::string& error) {
    unsigned long flags = MS_BIND;
    if (spec.recursive) flags |= MS_REC;
    if (mount(spec.source.c_str(), spec.target.c_str(), nullptr, flags, nullptr) != 0) {
        error = ErrnoMessage("bind mount " + spec.source + " -> " + spec.target);
        return false;
    }
    return VerifyBindMount(spec, source_st, error);
}

bool RemountReadOnly(const MountSpec& spec, std::string& error) {
    unsigned long flags = MS_REMOUNT | MS_RDONLY;
    if (spec.type == MountType::kBind) {
        flags |= MS_BIND;
        if (spec.recursive) flags |= MS_REC;
    }
    if (mount(nullptr, spec.target.c_str(), nullptr, flags, nullptr) != 0) {
        error = ErrnoMessage("remount target read-only");
        return false;
    }
    return true;
}

bool RemountBindReadOnly(const std::string& target, std::string& error) {
    if (mount(nullptr, target.c_str(), nullptr, MS_REMOUNT | MS_BIND | MS_RDONLY,
              nullptr) != 0) {
        error = ErrnoMessage("remount bound target read-only");
        return false;
    }
    return true;
}

std::string BuildTmpfsData(const MountSpec& spec, const AccessProfile& profile) {
    std::ostringstream data;
    data << "size=" << spec.tmpfs_size;
    const bool use_profile = spec.copy_app_access;
    if (use_profile) {
        data << ",uid=" << static_cast<unsigned long>(profile.uid)
             << ",gid=" << static_cast<unsigned long>(profile.gid)
             << ",mode=" << std::oct << (spec.has_mode ? spec.mode : 0770u) << std::dec;
    }
    if (spec.has_uid) data << ",uid=" << static_cast<unsigned long>(spec.uid);
    if (spec.has_gid) data << ",gid=" << static_cast<unsigned long>(spec.gid);
    if (spec.has_mode) data << ",mode=" << std::oct << spec.mode << std::dec;
    return data.str();
}

bool MountTmpfs(const MountSpec& spec, const AccessProfile& profile, std::string& error) {
    unsigned long flags = 0;
    if (spec.no_suid) flags |= MS_NOSUID;
    if (spec.no_dev) flags |= MS_NODEV;
    if (spec.no_exec) flags |= MS_NOEXEC;
    const std::string data = BuildTmpfsData(spec, profile);
    if (mount("tmpfs", spec.target.c_str(), "tmpfs", flags, data.c_str()) != 0) {
        error = ErrnoMessage("mount tmpfs at " + spec.target);
        return false;
    }
    return true;
}

bool PathAtOrUnder(const std::string& path, const std::string& root) {
    if (path == root) return true;
    if (root.empty() || path.size() <= root.size()) return false;
    return path.compare(0, root.size(), root) == 0 && path[root.size()] == '/';
}

std::string DecodeMountInfoPath(const std::string& value) {
    std::string out;
    out.reserve(value.size());
    const auto octal = [](char ch) { return ch >= '0' && ch <= '7'; };
    for (size_t i = 0; i < value.size(); ++i) {
        if (value[i] == '\\' && i + 3 < value.size() && octal(value[i + 1]) &&
            octal(value[i + 2]) && octal(value[i + 3])) {
            const int code = (value[i + 1] - '0') * 64 + (value[i + 2] - '0') * 8 +
                             (value[i + 3] - '0');
            out.push_back(static_cast<char>(code));
            i += 3;
        } else {
            out.push_back(value[i]);
        }
    }
    return out;
}

bool ReadMountPointsUnder(const std::string& root, std::vector<std::string>& out,
                          std::string& error) {
    out.clear();
    const int fd = open("/proc/self/mountinfo", O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        error = ErrnoMessage("open /proc/self/mountinfo");
        return false;
    }
    std::string text;
    char buffer[4096];
    while (true) {
        const ssize_t count = read(fd, buffer, sizeof(buffer));
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) {
            error = ErrnoMessage("read /proc/self/mountinfo");
            close(fd);
            return false;
        }
        if (count == 0) break;
        text.append(buffer, static_cast<size_t>(count));
    }
    close(fd);
    std::istringstream stream(text);
    std::string line;
    while (std::getline(stream, line)) {
        std::istringstream fields(line);
        std::string field;
        std::vector<std::string> parts;
        while (fields >> field) parts.push_back(field);
        if (parts.size() < 5) continue;
        const std::string mount_point = DecodeMountInfoPath(parts[4]);
        if (PathAtOrUnder(mount_point, root)) out.push_back(mount_point);
    }
    std::sort(out.begin(), out.end(), [](const std::string& a, const std::string& b) {
        if (a.size() != b.size()) return a.size() > b.size();
        return a > b;
    });
    return true;
}

bool DetachOwnedTarget(const std::string& target, MountState& state,
                       std::string& error) {
    auto it = state.owned_mounts.find(target);
    if (it == state.owned_mounts.end()) return true;
    if (umount2(target.c_str(), MNT_DETACH) != 0 && errno != EINVAL && errno != ENOENT) {
        error = ErrnoMessage("detach previous mount " + target);
        return false;
    }
    state.owned_mounts.erase(it);
    return true;
}

bool UnmountCommand(const MountSpec& spec, MountState& state, std::string& error) {
    std::vector<std::string> targets;
    if (spec.recursive) {
        if (!ReadMountPointsUnder(spec.target, targets, error)) return false;
    }
    if (targets.empty()) targets.push_back(spec.target);
    for (const auto& target : targets) {
        const int flags = spec.lazy ? MNT_DETACH : 0;
        if (umount2(target.c_str(), flags) != 0) {
            if (spec.optional && (errno == EINVAL || errno == ENOENT)) continue;
            error = ErrnoMessage("umount " + target);
            return false;
        }
    }
    for (auto it = state.owned_mounts.begin(); it != state.owned_mounts.end();) {
        if (PathAtOrUnder(*it, spec.target)) {
            it = state.owned_mounts.erase(it);
        } else {
            ++it;
        }
    }
    return true;
}

bool ParseMountOptions(const std::string& raw, unsigned long& flags, std::string& data) {
    data.clear();
    size_t begin = 0;
    while (begin <= raw.size()) {
        const size_t comma = raw.find(',', begin);
        const std::string option =
            raw.substr(begin, comma == std::string::npos ? std::string::npos : comma - begin);
        if (!option.empty()) {
            if (option == "ro") flags |= MS_RDONLY;
            else if (option == "rw") flags &= ~static_cast<unsigned long>(MS_RDONLY);
            else if (option == "nosuid") flags |= MS_NOSUID;
            else if (option == "suid") flags &= ~static_cast<unsigned long>(MS_NOSUID);
            else if (option == "nodev") flags |= MS_NODEV;
            else if (option == "dev") flags &= ~static_cast<unsigned long>(MS_NODEV);
            else if (option == "noexec") flags |= MS_NOEXEC;
            else if (option == "exec") flags &= ~static_cast<unsigned long>(MS_NOEXEC);
            else if (option == "sync") flags |= MS_SYNCHRONOUS;
            else if (option == "dirsync") flags |= MS_DIRSYNC;
            else if (option == "noatime") flags |= MS_NOATIME;
            else if (option == "atime") flags &= ~static_cast<unsigned long>(MS_NOATIME);
            else if (option == "nodiratime") flags |= MS_NODIRATIME;
            else if (option == "diratime") flags &= ~static_cast<unsigned long>(MS_NODIRATIME);
            else if (option == "relatime") flags |= MS_RELATIME;
            else if (option == "norelatime") flags &= ~static_cast<unsigned long>(MS_RELATIME);
            else if (option == "strictatime") flags |= MS_STRICTATIME;
            else if (option == "lazytime") flags |= MS_LAZYTIME;
            else if (option == "nolazytime") flags &= ~static_cast<unsigned long>(MS_LAZYTIME);
            else if (option == "mand") flags |= MS_MANDLOCK;
            else if (option == "nomand") flags &= ~static_cast<unsigned long>(MS_MANDLOCK);
            else if (option == "silent") flags |= MS_SILENT;
            else if (option == "loud") flags &= ~static_cast<unsigned long>(MS_SILENT);
            else {
                if (!data.empty()) data += ",";
                data += option;
            }
        }
        if (comma == std::string::npos) break;
        begin = comma + 1;
    }
    return true;
}

bool NeedsAccessTree(const MountSpec& spec);

bool IsSharedTmpfsSpec(const MountSpec& spec) {
    return spec.type == MountType::kTmpfs ||
           (spec.type == MountType::kMount && spec.fstype == "tmpfs");
}

std::string SharedTmpfsPath(const std::string& space_id, const std::string& target) {
    uint64_t hash = 1469598103934665603ULL;
    for (unsigned char ch : target) {
        hash ^= static_cast<uint64_t>(ch);
        hash *= 1099511628211ULL;
    }
    char hex[32] {};
    std::snprintf(hex, sizeof(hex), "%016llx",
                  static_cast<unsigned long long>(hash));
    return "/mnt/nsmount/spaces/" + space_id + "/tmpfs/" + hex;
}

bool IsMountPointPath(const std::string& path, bool& out, std::string& error) {
    out = false;
    std::vector<std::string> mount_points;
    if (!ReadMountPointsUnder(path, mount_points, error)) return false;
    for (const auto& mount_point : mount_points) {
        if (mount_point == path) {
            out = true;
            break;
        }
    }
    return true;
}

bool PrepareSharedTmpfsInternal(const std::string& space_id,
                                const std::vector<MountSpec>& specs,
                                MountState& shared_state, std::string& error) {
    for (const auto& spec : specs) {
        if (!IsSharedTmpfsSpec(spec)) continue;
        const std::string internal = SharedTmpfsPath(space_id, spec.target);
        if (shared_state.owned_mounts.count(internal) != 0) continue;
        if (!EnsureMountTarget(internal, true, error)) return false;
        unsigned long flags = 0;
        if (spec.no_suid) flags |= MS_NOSUID;
        if (spec.no_dev) flags |= MS_NODEV;
        if (spec.no_exec) flags |= MS_NOEXEC;
        std::string data;
        if (spec.type == MountType::kTmpfs) {
            data = "size=" + spec.tmpfs_size;
        } else {
            ParseMountOptions(spec.mount_options, flags, data);
            // Read-only is applied to the final bind target, not to the shared
            // source, so per-app access changes can still be performed.
            flags &= ~static_cast<unsigned long>(MS_RDONLY);
        }
        if (mount("tmpfs", internal.c_str(), "tmpfs", flags,
                  data.empty() ? nullptr : data.c_str()) != 0) {
            error = ErrnoMessage("mount shared tmpfs " + internal);
            return false;
        }
        shared_state.owned_mounts.insert(internal);
    }
    return true;
}

bool BindSharedTmpfsTarget(const MountSpec& spec, const std::string& space_id,
                           const AccessProfile& profile, MountState& state,
                           std::vector<std::string>& newly_mounted,
                           std::string& error) {
    const std::string internal = SharedTmpfsPath(space_id, spec.target);
    bool is_mount_point = false;
    if (!IsMountPointPath(internal, is_mount_point, error)) return false;
    if (!is_mount_point) {
        error = "shared tmpfs source is not visible in the final namespace: " + internal;
        return false;
    }
    if (!EnsureMountTarget(spec.target, true, error) ||
        !DetachOwnedTarget(spec.target, state, error)) {
        return false;
    }
    if (mount(internal.c_str(), spec.target.c_str(), nullptr, MS_BIND, nullptr) != 0) {
        error = ErrnoMessage("bind shared tmpfs " + internal + " -> " + spec.target);
        return false;
    }
    state.owned_mounts.insert(spec.target);
    newly_mounted.push_back(spec.target);
    if (NeedsAccessTree(spec) &&
        !ApplyAccessTree(spec.target, profile, spec, error)) {
        return false;
    }
    bool want_read_only = spec.read_only;
    if (spec.type == MountType::kMount) {
        unsigned long flags = 0;
        std::string data;
        ParseMountOptions(spec.mount_options, flags, data);
        if ((flags & MS_RDONLY) != 0) want_read_only = true;
    }
    if (want_read_only && !RemountBindReadOnly(spec.target, error)) return false;
    return true;
}

bool NeedsAccessTree(const MountSpec& spec) {
    return spec.copy_app_access || spec.has_uid || spec.has_gid || spec.has_mode ||
           !spec.selinux_context.empty();
}

bool RunExecCommand(const MountSpec& spec, std::string& error) {
    const pid_t pid = fork();
    if (pid < 0) {
        error = ErrnoMessage("fork exec command");
        return false;
    }
    if (pid == 0) {
        if (spec.exec_uid != 0) {
            const gid_t gid = static_cast<gid_t>(spec.exec_uid);
            if (setgroups(0, nullptr) != 0 || setgid(gid) != 0 ||
                setuid(static_cast<uid_t>(spec.exec_uid)) != 0) {
                _exit(126);
            }
        }
        execl("/system/bin/sh", "sh", "-c", spec.command.c_str(),
              static_cast<char*>(nullptr));
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            error = ErrnoMessage("wait exec command");
            return false;
        }
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0) return true;
    if (WIFSIGNALED(status)) {
        error = "exec command terminated by signal " + std::to_string(WTERMSIG(status)) +
                ": " + spec.command;
    } else {
        error = "exec command exited with status " + std::to_string(WEXITSTATUS(status)) +
                ": " + spec.command;
    }
    return false;
}

bool MakeDirectoryCommand(const MountSpec& spec, const AccessProfile& profile,
                          std::string& error) {
    if (!IsSafeAbsolutePath(spec.target)) {
        error = "unsafe mkdir path";
        return false;
    }
    int parent = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (parent < 0) {
        error = ErrnoMessage("open /");
        return false;
    }
    size_t start = 1;
    while (start <= spec.target.size()) {
        const size_t slash = spec.target.find('/', start);
        const std::string part = spec.target.substr(
            start, slash == std::string::npos ? std::string::npos : slash - start);
        if (part.empty()) {
            close(parent);
            error = "empty path component in mkdir path";
            return false;
        }
        const bool last = slash == std::string::npos;
        int next = openat(parent, part.c_str(),
                          O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (next < 0 && errno == ENOENT) {
            if (!last && !spec.parents) {
                close(parent);
                error = "mkdir parent directory is missing: " + spec.target;
                return false;
            }
            const mode_t create_mode =
                last && spec.has_mode ? static_cast<mode_t>(spec.mode) : 0755;
            if (mkdirat(parent, part.c_str(), create_mode) != 0 && errno != EEXIST) {
                error = ErrnoMessage("mkdir " + spec.target);
                close(parent);
                return false;
            }
            next = openat(parent, part.c_str(),
                          O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        }
        if (next < 0) {
            error = ErrnoMessage("open mkdir path component " + spec.target);
            close(parent);
            return false;
        }
        close(parent);
        parent = next;
        if (last) {
            uid_t uid = static_cast<uid_t>(-1);
            gid_t gid = static_cast<gid_t>(-1);
            if (spec.has_uid) uid = static_cast<uid_t>(spec.uid);
            else if (spec.copy_app_access) uid = profile.uid;
            if (spec.has_gid) gid = static_cast<gid_t>(spec.gid);
            else if (spec.copy_app_access) gid = profile.gid;
            if ((uid != static_cast<uid_t>(-1) || gid != static_cast<gid_t>(-1)) &&
                fchown(parent, uid, gid) != 0 && errno != EPERM) {
                error = ErrnoMessage("chown mkdir target");
                close(parent);
                return false;
            }
            if (spec.has_mode || spec.copy_app_access) {
                const mode_t mode = spec.has_mode
                                        ? static_cast<mode_t>(spec.mode)
                                        : static_cast<mode_t>(0770);
                if (fchmod(parent, mode) != 0) {
                    error = ErrnoMessage("chmod mkdir target");
                    close(parent);
                    return false;
                }
            }
            std::string context;
            if (spec.selinux_context == "auto" || spec.selinux_context == "app") {
                context = profile.selinux_context;
            } else if (!spec.selinux_context.empty()) {
                context = spec.selinux_context;
            }
            TrimTrailingNuls(context);
            if (!context.empty() &&
                fsetxattr(parent, "security.selinux", context.data(), context.size(), 0) != 0 &&
                errno != ENOTSUP && errno != EOPNOTSUPP) {
                error = ErrnoMessage("set SELinux context on mkdir target");
                close(parent);
                return false;
            }
            close(parent);
            return true;
        }
        start = slash + 1;
    }
    close(parent);
    error = "invalid mkdir path";
    return false;
}

bool ApplyChownCommand(const MountSpec& spec, std::string& error) {
    struct stat root_st {};
    if (lstat(spec.target.c_str(), &root_st) != 0) {
        error = ErrnoMessage("stat chown path " + spec.target);
        return false;
    }
    const uid_t uid = spec.has_uid ? static_cast<uid_t>(spec.uid) : static_cast<uid_t>(-1);
    const gid_t gid = spec.has_gid ? static_cast<gid_t>(spec.gid) : static_cast<gid_t>(-1);
    if (!spec.recursive) {
        if (chown(spec.target.c_str(), uid, gid) != 0) {
            error = ErrnoMessage("chown " + spec.target);
            return false;
        }
        return true;
    }
    size_t remaining = 10000;
    const auto recurse = [&](const auto& self, const std::string& path,
                             unsigned depth) -> bool {
        if (depth > 64 || remaining == 0) {
            error = "chown tree exceeds traversal limit";
            return false;
        }
        --remaining;
        if (lchown(path.c_str(), uid, gid) != 0) {
            error = ErrnoMessage("chown " + path);
            return false;
        }
        struct stat st {};
        if (lstat(path.c_str(), &st) != 0) {
            error = ErrnoMessage("stat chown path " + path);
            return false;
        }
        if (!S_ISDIR(st.st_mode)) return true;
        const int fd = open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) {
            error = ErrnoMessage("open chown directory " + path);
            return false;
        }
        DIR* dir = fdopendir(fd);
        if (dir == nullptr) {
            close(fd);
            error = ErrnoMessage("open chown directory " + path);
            return false;
        }
        bool ok = true;
        while (const dirent* entry = readdir(dir)) {
            if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
            const std::string child = path + "/" + entry->d_name;
            if (!self(self, child, depth + 1)) {
                ok = false;
                break;
            }
        }
        closedir(dir);
        return ok;
    };
    return recurse(recurse, spec.target, 0);
}

bool ApplyChmodCommand(const MountSpec& spec, std::string& error) {
    const mode_t mode = static_cast<mode_t>(spec.mode);
    if (!spec.recursive) {
        if (chmod(spec.target.c_str(), mode) != 0) {
            error = ErrnoMessage("chmod " + spec.target);
            return false;
        }
        return true;
    }
    size_t remaining = 10000;
    const auto recurse = [&](const auto& self, const std::string& path,
                             unsigned depth) -> bool {
        if (depth > 64 || remaining == 0) {
            error = "chmod tree exceeds traversal limit";
            return false;
        }
        --remaining;
        struct stat st {};
        if (lstat(path.c_str(), &st) != 0) {
            error = ErrnoMessage("stat chmod path " + path);
            return false;
        }
        if (S_ISLNK(st.st_mode)) return true;
        if (chmod(path.c_str(), mode) != 0) {
            error = ErrnoMessage("chmod " + path);
            return false;
        }
        if (!S_ISDIR(st.st_mode)) return true;
        const int fd = open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) {
            error = ErrnoMessage("open chmod directory " + path);
            return false;
        }
        DIR* dir = fdopendir(fd);
        if (dir == nullptr) {
            close(fd);
            error = ErrnoMessage("open chmod directory " + path);
            return false;
        }
        bool ok = true;
        while (const dirent* entry = readdir(dir)) {
            if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
            const std::string child = path + "/" + entry->d_name;
            if (!self(self, child, depth + 1)) {
                ok = false;
                break;
            }
        }
        closedir(dir);
        return ok;
    };
    return recurse(recurse, spec.target, 0);
}

bool ApplyChconCommand(const MountSpec& spec, std::string& error) {
    std::string context = spec.selinux_context;
    TrimTrailingNuls(context);
    if (context.empty()) {
        error = "empty SELinux context";
        return false;
    }
    size_t remaining = 10000;
    const auto recurse = [&](const auto& self, const std::string& path,
                             unsigned depth) -> bool {
        if (depth > 64 || remaining == 0) {
            error = "chcon tree exceeds traversal limit";
            return false;
        }
        --remaining;
        struct stat st {};
        if (lstat(path.c_str(), &st) != 0) {
            error = ErrnoMessage("stat chcon path " + path);
            return false;
        }
        if (!S_ISLNK(st.st_mode)) {
            if (setxattr(path.c_str(), "security.selinux", context.data(), context.size(), 0) != 0 &&
                errno != ENOTSUP && errno != EOPNOTSUPP) {
                error = ErrnoMessage("chcon " + path);
                return false;
            }
        }
        if (!S_ISDIR(st.st_mode)) return true;
        const int fd = open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) {
            error = ErrnoMessage("open chcon directory " + path);
            return false;
        }
        DIR* dir = fdopendir(fd);
        if (dir == nullptr) {
            close(fd);
            error = ErrnoMessage("open chcon directory " + path);
            return false;
        }
        bool ok = true;
        while (const dirent* entry = readdir(dir)) {
            if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
            const std::string child = path + "/" + entry->d_name;
            if (!self(self, child, depth + 1)) {
                ok = false;
                break;
            }
        }
        closedir(dir);
        return ok;
    };
    if (!spec.recursive) {
        struct stat st {};
        if (lstat(spec.target.c_str(), &st) != 0) {
            error = ErrnoMessage("stat chcon path " + spec.target);
            return false;
        }
        if (!S_ISLNK(st.st_mode)) {
            if (setxattr(spec.target.c_str(), "security.selinux", context.data(),
                         context.size(), 0) != 0 &&
                errno != ENOTSUP && errno != EOPNOTSUPP) {
                error = ErrnoMessage("chcon " + spec.target);
                return false;
            }
        }
        return true;
    }
    return recurse(recurse, spec.target, 0);
}

}  // namespace

bool InitializePrivateNamespace(std::string& error) {
    if (unshare(CLONE_NEWNS) != 0) {
        error = ErrnoMessage("unshare(CLONE_NEWNS)");
        return false;
    }
    // Hard requirement: no mount in this namespace may propagate to its
    // parent. MS_PRIVATE is recursive so existing submounts are covered too.
    if (mount(nullptr, "/", nullptr, MS_REC | MS_PRIVATE, nullptr) != 0) {
        error = ErrnoMessage("make mount namespace private");
        return false;
    }
    return true;
}

bool InitializeSharedNamespace(std::string& error) {
    if (unshare(CLONE_NEWNS) != 0) {
        error = ErrnoMessage("unshare(CLONE_NEWNS)");
        return false;
    }
    // The space namespace S is the propagation master. Every mount in S is
    // shared so mounts created by the holder are propagated into every app
    // namespace that was made a slave of S.
    if (mount(nullptr, "/", nullptr, MS_REC | MS_SHARED, nullptr) != 0) {
        error = ErrnoMessage("make mount namespace shared");
        return false;
    }
    return true;
}

bool PrepareSharedTmpfsMounts(const std::string& space_id,
                              const std::vector<MountSpec>& specs,
                              MountState& shared_state, std::string& error) {
    if (!IsValidSpaceId(space_id)) {
        error = "invalid space id";
        return false;
    }
    return PrepareSharedTmpfsInternal(space_id, specs, shared_state, error);
}

bool ResolveSpaceAccessProfile(const std::string& data_root,
                               const std::string& space_id,
                               const AppAccessHint& access_hint,
                               AccessProfile& out, std::string& error) {
    out = AccessProfile{};
    std::string apps_text;
    std::string apps_error;
    if (!ReadConfigFile(data_root + "/apps.conf", apps_text, apps_error, true)) {
        error = "cannot resolve access=app profile: " + apps_error;
        return false;
    }
    std::vector<AppMapping> mappings;
    if (!ParseAppsConf(apps_text, mappings, error)) return false;
    std::string package;
    std::string first_mapped_package;
    for (const auto& mapping : mappings) {
        if (mapping.space_id != space_id) continue;
        if (first_mapped_package.empty()) first_mapped_package = mapping.package_name;
        if (!access_hint.package_name.empty() &&
            mapping.package_name == access_hint.package_name) {
            package = mapping.package_name;
            break;
        }
    }
    if (package.empty()) package = first_mapped_package;
    if (package.empty()) {
        error = "access=app requires at least one package mapped to space '" + space_id + "'";
        return false;
    }

    std::vector<std::string> candidates;
    const auto add_candidate = [&](const std::string& candidate) {
        if (candidate.empty() || !IsSafeAbsolutePath(candidate)) return;
        if (candidate.rfind("/data/user/", 0) != 0 &&
            candidate.rfind("/data/user_de/", 0) != 0 &&
            candidate.rfind("/data/data/", 0) != 0) {
            return;
        }
        std::string trimmed = candidate;
        while (trimmed.size() > 1 && trimmed.back() == '/') trimmed.pop_back();
        if (trimmed.size() <= std::string("/data/user/").size()) return;
        const size_t slash = trimmed.rfind('/');
        if (slash == std::string::npos || trimmed.substr(slash + 1) != package) return;
        candidates.push_back(trimmed);
    };

    // The exact path reported by Zygisk is authoritative for this launch and
    // handles devices/ROMs where the fixed /data/user/<id> scan does not.
    add_candidate(access_hint.app_data_dir);

    DIR* users = opendir("/data/user");
    if (users != nullptr) {
        while (const dirent* entry = readdir(users)) {
            const std::string user = entry->d_name;
            if (user.empty() || user.find_first_not_of("0123456789") != std::string::npos) continue;
            add_candidate("/data/user/" + user + "/" + package);
        }
        closedir(users);
    }
    DIR* de_users = opendir("/data/user_de");
    if (de_users != nullptr) {
        while (const dirent* entry = readdir(de_users)) {
            const std::string user = entry->d_name;
            if (user.empty() || user.find_first_not_of("0123456789") != std::string::npos) continue;
            add_candidate("/data/user_de/" + user + "/" + package);
        }
        closedir(de_users);
    }
    add_candidate("/data/data/" + package);

    for (const auto& candidate : candidates) {
        struct stat st {};
        if (stat(candidate.c_str(), &st) != 0) {
            std::fprintf(stderr,
                         "nsmount-holder: cannot stat access=app candidate %s: %s\n",
                         candidate.c_str(), strerror(errno));
            continue;
        }
        if (!S_ISDIR(st.st_mode)) {
            std::fprintf(stderr,
                         "nsmount-holder: access=app candidate is not a directory: %s\n",
                         candidate.c_str());
            continue;
        }
        out.uid = st.st_uid;
        out.gid = st.st_gid;
        out.valid = true;
        if (!ReadSelinuxContext(candidate, out.selinux_context)) {
            std::fprintf(stderr,
                         "nsmount-holder: cannot read SELinux context from %s: %s\n",
                         candidate.c_str(), strerror(errno));
        }
        std::fprintf(stderr,
                     "nsmount-holder: access=app profile uid=%u gid=%u from %s\n",
                     static_cast<unsigned>(out.uid), static_cast<unsigned>(out.gid),
                     candidate.c_str());
        return true;
    }

    // Even when no data directory is visible, the UID/GID carried by the
    // request are still authoritative enough to apply ownership changes. Keep
    // the mount functional; context copying will be skipped if unavailable.
    if (access_hint.uid > 0) {
        out.uid = static_cast<uid_t>(access_hint.uid);
        out.gid = access_hint.gid > 0 ? static_cast<gid_t>(access_hint.gid)
                                      : static_cast<gid_t>(access_hint.uid);
        out.valid = true;
        std::fprintf(stderr,
                     "nsmount-holder: access=app falling back to request uid=%d gid=%d; "
                     "data directory context unavailable\n",
                     access_hint.uid, access_hint.gid);
        return true;
    }

    error = "mapped package data directory not found: " + package;
    return false;
}

bool ApplyMounts(const std::string& data_root, const std::string& space_id,
                 const std::vector<MountSpec>& specs,
                 const AppAccessHint& access_hint, MountState& state,
                 std::string& error) {
    AccessProfile profile;
    bool need_profile = false;
    for (const auto& spec : specs) {
        if (spec.copy_app_access || spec.selinux_context == "auto" ||
            spec.selinux_context == "app") {
            need_profile = true;
            break;
        }
    }
    if (need_profile &&
        !ResolveSpaceAccessProfile(data_root, space_id, access_hint, profile, error)) {
        return false;
    }

    std::vector<std::string> newly_mounted;
    const auto rollback = [&]() {
        for (auto it = newly_mounted.rbegin(); it != newly_mounted.rend(); ++it) {
            umount2(it->c_str(), MNT_DETACH);
            state.owned_mounts.erase(*it);
        }
    };

    for (const auto& spec : specs) {
        bool ok = true;
        switch (spec.type) {
            case MountType::kBind: {
                struct stat source_st {};
                if (stat(spec.source.c_str(), &source_st) != 0) {
                    error = ErrnoMessage("stat bind source " + spec.source);
                    ok = false;
                    break;
                }
                const bool target_is_dir = S_ISDIR(source_st.st_mode);
                if (!EnsureMountTarget(spec.target, target_is_dir, error) ||
                    !DetachOwnedTarget(spec.target, state, error)) {
                    ok = false;
                    break;
                }
                ok = MountBind(spec, source_st, error);
                if (ok) {
                    state.owned_mounts.insert(spec.target);
                    newly_mounted.push_back(spec.target);
                    if (NeedsAccessTree(spec) &&
                        !ApplyAccessTree(spec.target, profile, spec, error)) {
                        ok = false;
                    }
                    if (ok && spec.read_only && !RemountReadOnly(spec, error)) ok = false;
                }
                break;
            }
            case MountType::kTmpfs: {
                ok = BindSharedTmpfsTarget(spec, space_id, profile, state,
                                           newly_mounted, error);
                break;
            }
            case MountType::kMount: {
                if (IsSharedTmpfsSpec(spec)) {
                    ok = BindSharedTmpfsTarget(spec, space_id, profile, state,
                                               newly_mounted, error);
                    break;
                }
                if (!EnsureMountTarget(spec.target, true, error) ||
                    !DetachOwnedTarget(spec.target, state, error)) {
                    ok = false;
                    break;
                }
                unsigned long flags = 0;
                if (spec.no_suid) flags |= MS_NOSUID;
                if (spec.no_dev) flags |= MS_NODEV;
                if (spec.no_exec) flags |= MS_NOEXEC;
                if (spec.read_only) flags |= MS_RDONLY;
                std::string data;
                ParseMountOptions(spec.mount_options, flags, data);
                const char* source =
                    spec.source == "none" ? "none" : spec.source.c_str();
                if (mount(source, spec.target.c_str(), spec.fstype.c_str(), flags,
                          data.empty() ? nullptr : data.c_str()) != 0) {
                    error = ErrnoMessage("mount -t " + spec.fstype + " " + spec.target);
                    ok = false;
                    break;
                }
                state.owned_mounts.insert(spec.target);
                newly_mounted.push_back(spec.target);
                if (NeedsAccessTree(spec) &&
                    !ApplyAccessTree(spec.target, profile, spec, error)) {
                    ok = false;
                }
                break;
            }
            case MountType::kUmount: {
                ok = UnmountCommand(spec, state, error);
                break;
            }
            case MountType::kRemount: {
                unsigned long flags = MS_REMOUNT;
                if (spec.no_suid) flags |= MS_NOSUID;
                if (spec.no_dev) flags |= MS_NODEV;
                if (spec.no_exec) flags |= MS_NOEXEC;
                std::string data;
                ParseMountOptions(spec.mount_options, flags, data);
                if (spec.read_only) flags |= MS_RDONLY;
                if (spec.read_write) flags &= ~static_cast<unsigned long>(MS_RDONLY);
                if (mount(nullptr, spec.target.c_str(), nullptr, flags,
                          data.empty() ? nullptr : data.c_str()) != 0) {
                    const int first_errno = errno;
                    if (first_errno == EINVAL &&
                        mount(nullptr, spec.target.c_str(), nullptr, flags | MS_BIND,
                              data.empty() ? nullptr : data.c_str()) == 0) {
                        break;
                    }
                    if (first_errno == EINVAL) errno = first_errno;
                    error = ErrnoMessage("remount " + spec.target);
                    ok = false;
                }
                break;
            }
            case MountType::kMove: {
                struct stat source_st {};
                if (stat(spec.source.c_str(), &source_st) != 0) {
                    error = ErrnoMessage("stat move source " + spec.source);
                    ok = false;
                    break;
                }
                if (!EnsureMountTarget(spec.target, S_ISDIR(source_st.st_mode), error) ||
                    !DetachOwnedTarget(spec.target, state, error)) {
                    ok = false;
                    break;
                }
                if (mount(spec.source.c_str(), spec.target.c_str(), nullptr, MS_MOVE,
                          nullptr) != 0) {
                    error = ErrnoMessage("move " + spec.source + " -> " + spec.target);
                    ok = false;
                    break;
                }
                state.owned_mounts.erase(spec.source);
                state.owned_mounts.insert(spec.target);
                break;
            }
            case MountType::kPropagate: {
                unsigned long flags = MS_REC;
                switch (spec.propagate) {
                    case PropagateMode::kPrivate: flags |= MS_PRIVATE; break;
                    case PropagateMode::kShared: flags |= MS_SHARED; break;
                    case PropagateMode::kSlave: flags |= MS_SLAVE; break;
                    case PropagateMode::kUnbindable: flags |= MS_UNBINDABLE; break;
                }
                if (mount(nullptr, spec.target.c_str(), nullptr, flags, nullptr) != 0) {
                    error = ErrnoMessage("propagate " + spec.target);
                    ok = false;
                }
                break;
            }
            case MountType::kMkdir: {
                ok = MakeDirectoryCommand(spec, profile, error);
                break;
            }
            case MountType::kChown: {
                ok = ApplyChownCommand(spec, error);
                break;
            }
            case MountType::kChmod: {
                ok = ApplyChmodCommand(spec, error);
                break;
            }
            case MountType::kChcon: {
                ok = ApplyChconCommand(spec, error);
                break;
            }
            case MountType::kExec: {
                ok = RunExecCommand(spec, error);
                break;
            }
        }
        if (!ok) {
            rollback();
            return false;
        }
    }
    return true;
}

}  // namespace nsmount
