// SPDX-License-Identifier: Apache-2.0
//
// Owns resident per-space mount-namespace holders.
//
// A holder is forked by the daemon, enters the zygote mount namespace, unshares
// a shared namespace S, makes every mount in S shared, and reports an FD for S.
// The daemon returns that FD to the app in preAppSpecialize. The app enters S,
// unshares its own namespace P and makes P a slave of S. After specialization
// the daemon asks the holder to apply the space's mount rules inside S; shared
// propagation delivers them to the app's final namespace.
//
// Each holder tracks the app PIDs registered for its space. Only when it
// observes a registered app process exit and no registered app remains alive
// does it destroy itself.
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
    int holder_apply_timeout_ms = 60000;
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

    // Ensures the space holder exists, registers app_pid with it for exit
    // monitoring, and returns a duplicate FD for the space namespace S.
    bool AcquireSpace(const std::string& space_id, const AppAccessHint& access_hint,
                      int32_t app_pid, int& out_namespace_fd, std::string& error);

    // Prepares shared tmpfs sources in the holder's space S, then applies the
    // space's mounts.conf inside the supplied final app mount namespace. A
    // forked applier enters that namespace and applies the configuration there
    // so mounts below Android's per-app mounts remain visible to the app.
    bool ApplyToNamespace(const std::string& space_id,
                          const AppAccessHint& access_hint,
                          int app_mount_ns_fd, std::string& error);

    // Reaps holders that exited on their own after their last tracked app left.
    void ReapDeadHolders();

    void Shutdown();

    size_t holder_count() const { return holders_.size(); }

private:
    struct Holder {
        pid_t pid = -1;
        int control_fd = -1;
        int namespace_fd = -1;
        uint64_t namespace_inode = 0;
        std::string space_id;
    };

    bool ReadMappings(std::vector<AppMapping>& out, std::string& error);
    bool EnsureHolder(const std::string& space_id, int32_t app_pid,
                      std::string& error);
    bool StartHolder(const std::string& space_id, int32_t app_pid,
                     Holder& out_holder, std::string& error);
    bool AddTrackedPid(int control_fd, int32_t app_pid, std::string& error);
    bool PrepareOnHolder(int control_fd, std::string& error);
    void DropHolder(std::map<std::string, Holder>::iterator it);
    void RetireHolder(const std::string& space_id);

    NamespaceManagerConfig config_;
    std::map<std::string, Holder> holders_;
};

}  // namespace nsmount

#endif  // NSMOUNT_NAMESPACE_MANAGER_H
