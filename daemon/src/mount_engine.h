// SPDX-License-Identifier: Apache-2.0
#ifndef NSMOUNT_MOUNT_ENGINE_H
#define NSMOUNT_MOUNT_ENGINE_H

#include <sys/types.h>

#include <cstdint>
#include <string>
#include <vector>

#include "nsmount_config.h"

namespace nsmount {

struct AccessProfile {
    bool valid = false;
    uid_t uid = 0;
    gid_t gid = 0;
    std::string selinux_context;
};

// Per-request information from Zygisk preAppSpecialize. The data directory is
// used as a privileged hint to resolve the app's file ownership/context; it is
// never used for package authorization.
struct AppAccessHint {
    int32_t uid = -1;
    int32_t gid = -1;
    std::string package_name;
    std::string app_data_dir;
};

// Called in the newly forked namespace holder. Unshares the mount namespace
// and makes all propagation private before any mount is created.
bool InitializePrivateNamespace(std::string& error);

// Executes every mount line inside the holder's private mount namespace.
// Mounts made here are never visible in init/Zygote or another space.
bool ApplyMounts(const std::string& data_root, const std::string& space_id,
                 const std::vector<MountSpec>& specs,
                 const AppAccessHint& access_hint, std::string& error);

// Resolves UID/GID/SELinux context for the requesting app when it is mapped to
// the space (otherwise the first mapped app). The exact app_data_dir and
// UID/GID from the request are privileged hints, with a filesystem-scan
// fallback. Used by the opt-in access=app / context=auto mount options.
bool ResolveSpaceAccessProfile(const std::string& data_root,
                               const std::string& space_id,
                               const AppAccessHint& access_hint,
                               AccessProfile& out, std::string& error);

}  // namespace nsmount

#endif  // NSMOUNT_MOUNT_ENGINE_H
