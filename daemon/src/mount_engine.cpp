// SPDX-License-Identifier: Apache-2.0
#include "mount_engine.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <sstream>
#include <utility>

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
        const int next = openat(parent, part.c_str(),
                                O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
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

bool ReadSelinuxContext(const std::string& path, std::string& out) {
    char value[512] {};
    const ssize_t length = getxattr(path.c_str(), "security.selinux", value, sizeof(value));
    if (length <= 0 || static_cast<size_t>(length) >= sizeof(value)) return false;
    out.assign(value, static_cast<size_t>(length));
    return true;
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
    if (!context.empty()) {
        if (fsetxattr(fd, "security.selinux", context.data(), context.size(), 0) != 0 &&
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

bool MountBind(const MountSpec& spec, std::string& error) {
    unsigned long flags = MS_BIND;
    if (spec.recursive) flags |= MS_REC;
    if (mount(spec.source.c_str(), spec.target.c_str(), nullptr, flags, nullptr) != 0) {
        error = ErrnoMessage("bind mount " + spec.source + " -> " + spec.target);
        return false;
    }
    return true;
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

bool ResolveSpaceAccessProfile(const std::string& data_root,
                               const std::string& space_id,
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
    for (const auto& mapping : mappings) {
        if (mapping.space_id == space_id) {
            package = mapping.package_name;
            break;
        }
    }
    if (package.empty()) {
        error = "access=app requires at least one package mapped to space '" + space_id + "'";
        return false;
    }

    DIR* users = opendir("/data/user");
    if (users != nullptr) {
        while (const dirent* entry = readdir(users)) {
            const std::string user = entry->d_name;
            if (user.empty() || user.find_first_not_of("0123456789") != std::string::npos) continue;
            const std::string app_dir = "/data/user/" + user + "/" + package;
            struct stat st {};
            if (stat(app_dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) continue;
            out.uid = st.st_uid;
            out.gid = st.st_gid;
            out.valid = true;
            ReadSelinuxContext(app_dir, out.selinux_context);
            closedir(users);
            return true;
        }
        closedir(users);
    }
    const std::string legacy = "/data/data/" + package;
    struct stat st {};
    if (stat(legacy.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
        out.uid = st.st_uid;
        out.gid = st.st_gid;
        out.valid = true;
        ReadSelinuxContext(legacy, out.selinux_context);
        return true;
    }
    error = "mapped package data directory not found: " + package;
    return false;
}

bool ApplyMounts(const std::string& data_root, const std::string& space_id,
                 const std::vector<MountSpec>& specs, std::string& error) {
    AccessProfile profile;
    bool need_profile = false;
    for (const auto& spec : specs) {
        if (spec.copy_app_access || spec.selinux_context == "auto" ||
            spec.selinux_context == "app") {
            need_profile = true;
            break;
        }
    }
    if (need_profile && !ResolveSpaceAccessProfile(data_root, space_id, profile, error)) {
        return false;
    }

    std::vector<std::string> mounted;
    for (const auto& spec : specs) {
        struct stat source_st {};
        bool target_is_dir = true;
        if (spec.type == MountType::kBind) {
            if (stat(spec.source.c_str(), &source_st) != 0) {
                error = ErrnoMessage("stat bind source " + spec.source);
                break;
            }
            target_is_dir = S_ISDIR(source_st.st_mode);
        }
        if (!EnsureMountTarget(spec.target, target_is_dir, error)) break;

        bool ok = spec.type == MountType::kBind ? MountBind(spec, error)
                                                : MountTmpfs(spec, profile, error);
        if (!ok) break;
        mounted.push_back(spec.target);

        if (spec.copy_app_access || spec.has_uid || spec.has_gid || spec.has_mode ||
            !spec.selinux_context.empty()) {
            if (!ApplyAccessTree(spec.target, profile, spec, error)) break;
        }
        if (spec.read_only && !RemountReadOnly(spec, error)) break;
    }
    if (!error.empty()) {
        for (auto it = mounted.rbegin(); it != mounted.rend(); ++it) {
            umount2(it->c_str(), MNT_DETACH);
        }
        return false;
    }
    return true;
}

}  // namespace nsmount
