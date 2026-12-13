// SPDX-License-Identifier: Apache-2.0
//
// Owns namespace application for mapped apps.
//
// The normal path no longer returns a holder namespace to the app. The Zygisk
// post-specialization callback asks the root companion to open the app's final
// /proc/<pid>/ns/mnt, and the daemon applies the space's mounts.conf in a short
// lived helper that setns()es into that exact namespace. This is important:
// Android replaces /data/user with an app-specific tmpfs after
// preAppSpecialize, so mounts created before that point are hidden.
//
// The legacy holder API remains available for protocol compatibility, but the
// Zygisk module now uses kResolveMapping + kApplyNamespace.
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

    // Legacy holder lookup. Retained for protocol compatibility only.
    bool GetNamespace(const std::string& space_id, const AppAccessHint& access_hint,
                      int app_mount_ns_fd, int& out_fd, std::string& error);

    // Applies mounts.conf inside the supplied final app mount namespace. The
    // mount work happens in a forked helper so the daemon itself never leaves
    // its own namespace. The helper must not unshare again: doing so would
    // create yet another namespace and leave the app unchanged.
    bool ApplyToNamespace(const std::string& space_id,
                          const AppAccessHint& access_hint,
                          int app_mount_ns_fd, std::string& error);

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
