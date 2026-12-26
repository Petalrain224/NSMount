// SPDX-License-Identifier: Apache-2.0
//
// NSMount configuration model.
//
// The parser is shared by the root daemon and the Zygisk module so both sides
// interpret apps.conf exactly the same way. Configuration files are treated as
// untrusted text: they are size bounded, strictly parsed, and never evaluated
// as shell input (except for the explicit `exec` command).
#ifndef NSMOUNT_CONFIG_H
#define NSMOUNT_CONFIG_H

#include <cstdint>
#include <string>
#include <vector>

namespace nsmount {

constexpr const char* kDefaultDataRoot = "/data/adb/nsmount";
constexpr const char* kDefaultSocketName = "nsmount";
constexpr size_t kMaxConfigBytes = 1024 * 1024;

struct AppMapping {
    std::string package_name;
    std::string space_id;
};

enum class MountType {
    kBind,
    kTmpfs,
    kMount,
    kUmount,
    kRemount,
    kMove,
    kPropagate,
    kMkdir,
    kChown,
    kChmod,
    kChcon,
    kExec,
};

enum class PropagateMode {
    kPrivate,
    kShared,
    kSlave,
    kUnbindable,
};

// One line of spaces/<space-id>/mounts.conf.
//
// Mount commands:
//   bind <source> <target> [ro] [recursive] [access=app] [uid=N] [gid=N]
//        [mode=OCTAL] [context=auto|SELINUX] [nosuid] [nodev] [noexec]
//   tmpfs <target> [size=16m] [ro] [nosuid] [nodev] [noexec] [access=app]
//         [uid=N] [gid=N] [mode=OCTAL] [context=auto|SELINUX]
//   mount <source|none> <target> -t <fstype> [-o <opts>] [options...]
//   umount <target> [lazy] [recursive] [optional]
//   remount <target> [ro|rw] [-o <opts>]
//   move <source> <target>
//   propagate <target> private|shared|slave|unbindable
// File commands:
//   mkdir <path> [uid=N] [gid=N] [mode=OCTAL] [parents]
//   chown <uid>[:<gid>] <path> [recursive]
//   chmod <mode> <path> [recursive]
//   chcon <context> <path> [recursive]
// Command execution:
//   exec [as=root|0|<uid>] <command...>
struct MountSpec {
    MountType type = MountType::kBind;
    std::string source;
    std::string target;
    std::string tmpfs_size = "16m";
    std::string fstype;
    std::string mount_options;
    std::string command;
    PropagateMode propagate = PropagateMode::kPrivate;
    bool recursive = false;
    bool read_only = false;
    bool read_write = false;
    bool lazy = false;
    bool optional = false;
    bool parents = false;
    bool no_suid = false;
    bool no_dev = false;
    bool no_exec = false;
    bool copy_app_access = false;
    bool has_uid = false;
    bool has_gid = false;
    bool has_mode = false;
    int32_t uid = -1;
    int32_t gid = -1;
    uint32_t mode = 0;
    std::string selinux_context;
    int32_t exec_uid = 0;
};

bool IsValidSpaceId(const std::string& value);
bool IsValidPackageName(const std::string& value);
bool IsSafeAbsolutePath(const std::string& value);

// Parses apps.conf. Duplicate package names are rejected so a package can
// never silently belong to two spaces.
bool ParseAppsConf(const std::string& text, std::vector<AppMapping>& out,
                   std::string& error);

// Parses a mounts.conf. Commands are executed in file order; the same target
// may be referenced by multiple commands (for example bind followed by
// remount).
bool ParseMountsConf(const std::string& text, std::vector<MountSpec>& out,
                     std::string& error);

// Reads a regular file with optional root ownership/permission checks.
bool ReadConfigFile(const std::string& path, std::string& out, std::string& error,
                    bool require_root_owned = false);

// Returns the configured space for a package, or false when it is unmapped.
bool LookupAppSpace(const std::vector<AppMapping>& mappings,
                    const std::string& package_name, std::string& out_space);

}  // namespace nsmount

#endif  // NSMOUNT_CONFIG_H
