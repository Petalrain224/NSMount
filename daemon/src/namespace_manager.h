// SPDX-License-Identifier: Apache-2.0
//
// Owns one persistent namespace-holder process per space.
//
// The daemon itself never calls unshare/setns. A holder process unshares a
// private mount namespace, applies that space's mounts.conf inside it, and
// then sleeps until the daemon (or a parent-death signal) releases it. The
// mount namespace FD is therefore the unit handed to Zygisk.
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
    // caller owns the FD. If mounts.conf changed since the holder was created,
    // the old holder is retired and a new namespace is built. The access hint
    // supplies the requesting app's data directory and UID/GID for access=app.
    bool GetNamespace(const std::string& space_id, const AppAccessHint& access_hint,
                      int& out_fd, std::string& error);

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
    };

    bool ReadMappings(std::vector<AppMapping>& out, std::string& error);
    bool StatMountsConfig(const std::string& space_id, ConfigSignature& out,
                          std::string& error);
    bool EnsureHolder(const std::string& space_id, const AppAccessHint& access_hint,
                      std::string& error);
    bool StartHolder(const std::string& space_id, const ConfigSignature& signature,
                     const AppAccessHint& access_hint, std::string& error);
    void RetireHolder(const std::string& space_id);
    bool HolderAlive(const Holder& holder);

    NamespaceManagerConfig config_;
    std::map<std::string, Holder> holders_;
};

}  // namespace nsmount

#endif  // NSMOUNT_NAMESPACE_MANAGER_H
