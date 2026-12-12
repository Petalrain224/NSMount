// SPDX-License-Identifier: Apache-2.0
#ifndef NSMOUNT_MOUNT_ENGINE_H
#define NSMOUNT_MOUNT_ENGINE_H

#include <sys/types.h>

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

// Called in the newly forked namespace holder. Unshares the mount namespace
// and makes all propagation private before any mount is created.
bool InitializePrivateNamespace(std::string& error);

// Executes every mount line inside the holder's private mount namespace.
// Mounts made here are never visible in init/Zygote or another space.
bool ApplyMounts(const std::string& data_root, const std::string& space_id,
                 const std::vector<MountSpec>& specs, std::string& error);

// Resolves UID/GID/SELinux context from the first application mapped to a
// space. Used by the opt-in access=app / context=auto mount options.
bool ResolveSpaceAccessProfile(const std::string& data_root,
                               const std::string& space_id,
                               AccessProfile& out, std::string& error);

}  // namespace nsmount

#endif  // NSMOUNT_MOUNT_ENGINE_H
