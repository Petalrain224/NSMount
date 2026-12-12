// SPDX-License-Identifier: Apache-2.0
//
// Owns persistent namespace-holder processes.
//
// The daemon still never permanently joins a mount namespace itself. A holder
// child first joins the requesting app's current mount-namespace FD (when one
// was supplied), then unshares a private clone and applies that space's
// mounts.conf. Cloning the requester's view is important: Android builds an
// app-specific app-data mount tree, so a namespace derived from the daemon's
// own tree can contain the right-looking path names but the wrong dentries.
//
// Holders are keyed by space + package/UID and rebuilt when the requesting
// app's mount namespace changes. This avoids handing one app's private data
// view to another app that happens to share the same space.
#ifndef NSMOUNT_NAMESPACE_MANAGER_H
#define NSMOUNT_NAMESPACE_MANAGER_H

#include <sys/types.h>

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "mount_engine.h"
#include "nsmount_config.h"

namespace nsmount {

struct NamespaceManagerConfig {
    std::string data_root = "/data/adb/nsmount";
    int holder_start_timeout_ms = 15000;
};

class NamespaceManager {
public:
    explicit NamespaceManager(NamespaceManagerConfig config);
    ~NamespaceManager();

    NamespaceManager(const NamespaceManager&) = delete;
    NamespaceManager& operator=(const NamespaceManager&) = delete;

    bool EnsureLayout(std::string& error);

    // Looks up package_name in apps.conf. `found` is false for an unmapped
    // package; `error` is non-empty only for an actual read/parse failure.
    bool ResolvePackage(const std::string& package_name, std::string& out_space,
                        bool& found, std::string& error);

    // Returns an open FD for the held mount namespace of `space_id`. The
    // caller owns the FD. app_mount_ns_fd is the requesting process's
    // /proc/self/ns/mnt FD (or -1 if unavailable); the holder clones that
    // namespace instead of the daemon's. If mounts.conf changed since the
    // holder was created, the old holder is retired and a new namespace is
    // built. The access hint supplies the requesting app's data directory and
    // UID/GID for access=app.
    bool GetNamespace(const std::string& space_id, const AppAccessHint& access_hint,
                      int app_mount_ns_fd, int& out_fd, std::string& error);

    void Shutdown();

    size_t holder_count() const { return holders_.size(); }

private:
    struct ConfigSignature {
        int64_t size = -1;
        int64_t mtime_sec = -1;
        int64_t mtime_nsec = -1;
        bool operator==(const ConfigSignature& other) const {
            return size == other.size && mtime_sec == other.mtime_sec &&
                   mtime_nsec == other.mtime_nsec;
        }
    };

    struct Holder {
        pid_t pid = -1;
        int lifecycle_write_fd = -1;
        ConfigSignature signature;
        uint64_t namespace_inode = 0;
        std::string space_id;
        std::string package_name;
        int32_t uid = -1;
        uint64_t app_namespace_inode = 0;
    };

    static std::string HolderKey(const std::string& space_id,
                                 const AppAccessHint& access_hint);
    static uint64_t AppNamespaceInode(int app_mount_ns_fd);
    bool ReadMappings(std::vector<AppMapping>& out, std::string& error);
    bool StatMountsConfig(const std::string& space_id, ConfigSignature& out,
                          std::string& error);
    bool EnsureHolder(const std::string& space_id, const AppAccessHint& access_hint,
                      int app_mount_ns_fd, uint64_t app_namespace_inode,
                      std::string& out_holder_key, std::string& error);
    bool StartHolder(const std::string& space_id, const ConfigSignature& signature,
                     const AppAccessHint& access_hint, int app_mount_ns_fd,
                     uint64_t app_namespace_inode, std::string& out_holder_key,
                     std::string& error);
    void RetireHolder(const std::string& holder_key);
    void RetireHoldersForSpace(const std::string& space_id);
    bool HolderAlive(const Holder& holder);

    NamespaceManagerConfig config_;
    std::map<std::string, Holder> holders_;
};

}  // namespace nsmount

#endif  // NSMOUNT_NAMESPACE_MANAGER_H
