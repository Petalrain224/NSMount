// SPDX-License-Identifier: Apache-2.0
#ifndef NSMOUNT_MOUNT_ENGINE_H
#define NSMOUNT_MOUNT_ENGINE_H

#include <sys/types.h>

#include <cstdint>
#include <set>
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

// Tracks mountpoints created by a space holder so a repeated configuration
// pass can replace them instead of stacking duplicate mounts. The holder keeps
// one instance for its whole lifetime.
struct MountState {
    std::set<std::string> owned_mounts;
};

// Called in the newly forked space holder after it setns()es into the zygote
// mount namespace. Unshares S and makes every mount in S shared so mounts
// created by the holder propagate into app namespaces that are slaves of S.
bool InitializeSharedNamespace(std::string& error);

// Kept for callers that intentionally want a private namespace.
bool InitializePrivateNamespace(std::string& error);

// Creates the holder-owned shared tmpfs sources for every tmpfs command in
// the space namespace S. Existing sources are kept so multiple apps mapped to
// the same space share the same tmpfs data.
bool PrepareSharedTmpfsMounts(const std::string& space_id,
                              const std::vector<MountSpec>& specs,
                              MountState& shared_state, std::string& error);

// Executes every mounts.conf command inside the app's final mount namespace.
// tmpfs commands bind the holder-owned shared tmpfs source to the configured
// target instead of creating an unshared tmpfs.
bool ApplyMounts(const std::string& data_root, const std::string& space_id,
                 const std::vector<MountSpec>& specs,
                 const AppAccessHint& access_hint, MountState& state,
                 std::string& error);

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
