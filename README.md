# NSMount

[English](README.md) | [简体中文](README.zh-CN.md)

NSMount is a root/Zygisk mount-namespace manager. A **space** is a named set of
mount rules. When a mapped app starts, NSMount waits until Android has finished
app specialization, then applies the space's mount rules to that app's final
private mount namespace. The app process never reads the root-only
configuration itself: the root companion and daemon re-check every request.
Unmapped apps receive `kNotFound`, no namespace FD, and no NSMount mounts.

## Design

- `nsmount-daemon` owns the root-only abstract Unix socket (`@nsmount`) and
  reads `apps.conf` authoritatively on every request.
- In Zygisk `preAppSpecialize`, the module only handles normal app UIDs
  (10000-19999). It determines the package name, creates a private control
  socketpair, exempts the app-side FD, connects to the root companion, and
  sends `kResolveMapping` together with the companion-side control FD.
- The companion forwards `kResolveMapping` to the daemon. If the daemon replies
  `kNotFound`, the companion closes the control FD and the app returns
  immediately without blocking or receiving a namespace FD. If the package is
  mapped, the companion returns `kOk` and the space ID, keeps the control FD,
  and waits for the app to reach `postAppSpecialize`.
- In `postAppSpecialize`, the app writes a ready byte and blocks. The companion
  then opens `/proc/<pid>/ns/mnt` for that exact app process and sends
  `kApplyNamespace` with the namespace FD to the daemon.
- The daemon re-resolves the package against `apps.conf`, forks a short-lived
  applier, and the applier calls `setns()` on the final app mount namespace,
  verifies that it joined the supplied namespace inode, and applies the
  space's `mounts.conf`. It does not `unshare()`, because the app's final
  namespace must be the one receiving the mounts. The result is returned to the
  companion and then to the blocked app.
- The module installs no hooks and requests `DLCLOSE_MODULE_LIBRARY`, so Zygisk
  can unmap the module after specialization instead of leaving its library
  resident in the target.
- NSMount never performs global unmounts. Mounts live in each app's private
  mount namespace and are released by the kernel when that namespace is gone.
  Stopping the daemon stops future apply requests; already-running mapped apps
  keep their current mounts until they are force-stopped.

## Configuration

Root: `/data/adb/nsmount/`

### `apps.conf`

```conf
# <package> <space-id>
com.example.app work
com.example.other media
```

Rules:

- Exactly two whitespace-separated fields per non-comment line.
- Package names must be valid Android package names.
- Space IDs match `[A-Za-z0-9][A-Za-z0-9._-]{0,63}`.
- Duplicate package mappings are rejected.

### `spaces/<space-id>/mounts.conf`

```conf
# bind <source> <target> [options...]
bind /data/local/tmp/nsmount-src /mnt/nsmount/src ro recursive

# tmpfs <target> <size> [options...]
tmpfs /mnt/nsmount/cache 64m nosuid nodev noexec mode=0770
```

Paths must be absolute, contain no whitespace, may not be `/`, and may not
contain `..`. Trailing and repeated slashes are normalized. Options may be
separated by whitespace or commas. Intermediate symlinks such as
`/data/data` are followed, but the final target may not itself be a symlink.

Supported options:

- `ro`
- `nosuid`, `nodev`, `noexec`
- `recursive` (bind only)
- `access=app`
- `uid=N`, `gid=N`, `mode=OCTAL`
- `context=auto|app|u:object_r:...`

`access=app` and `context=auto|app` use the exact `app_data_dir` reported by
Zygisk for the requesting launch, read that directory's UID/GID and
`security.selinux` context, then **recursively modify the mounted tree**. If the
directory is unavailable, NSMount falls back to the request UID/GID and skips
context copying. This is explicit opt-in and high risk. Bind mounts do not copy
ownership unless requested.

Each mapped app launch receives the mount rules in its own final mount
namespace. `access=app` and `context=auto|app` therefore resolve against that
request's own data directory and UID/GID, so different apps mapped to the same
space get isolated results even though the configured rules are shared.

The daemon re-reads `apps.conf` and `mounts.conf` for every request.
Configuration changes take effect the next time a mapped app is started;
already-running apps stay in their current namespace until force-stopped.

## Building

Native and APK builds are performed by GitHub Actions. Locally on Linux:

```bash
ANDROID_NDK_HOME=/path/to/ndk scripts/build-native.sh
scripts/package-module.sh
./gradlew assembleDebug
```

The workflow also runs host-side parser/IPC tests.

## Installation and device acceptance

1. Install `nsmount-module.zip` in Magisk/KernelSU with Zygisk enabled.
2. Install the manager APK.
3. Create two spaces and configure different `bind`/`tmpfs` mounts.
4. Map app A to one space and app B to the other in the manager or in
   `apps.conf`.
5. Force-stop and start A. Check `cat /proc/<A-pid>/mountinfo`.
6. Start an unmapped app C and verify its mountinfo contains no NSMount mount.
7. Stop the daemon and verify no global mounts remain. Apps that were already
   running keep their private namespace mounts until they are force-stopped.

Configuration changes take effect for apps started after the change.
Already-running apps stay in their old namespace until force-stopped.

## Device diagnostics

After force-stopping and starting a mapped app:

```bash
# App/companion decisions, mapping resolution, and mount-apply results
adb logcat -d -s NSMount

# Daemon-side authorization, mapping resolution, and applier/mount errors
adb shell su -c 'tail -n 200 /data/adb/nsmount/daemon.log'

# Confirm the target entered a different mount namespace and can see mounts
adb shell su -c 'cat /proc/<target-pid>/mountinfo'
adb shell su -c 'readlink /proc/<target-pid>/ns/mnt'
adb shell su -c 'readlink /proc/1/ns/mnt'
```

An unmapped app should log `package is not mapped`, and its mountinfo must not
contain the configured NSMount targets. A mapped app should log `applied space`
after `prepared space`; mount failures are reported as `mount application
failed` in logcat and in `daemon.log`.

## Known device risks

- Applying mounts after specialization depends on the root companion being
  able to open `/proc/<pid>/ns/mnt`, and on the daemon/applier retaining the
  capabilities needed for `setns()` and `mount()`. Failures are logged by the
  companion (`cannot open final app mount namespace`) and by the applier.
- SELinux policy must permit the companion/daemon/`SCM_RIGHTS` path and
  namespace operations on the device.
- `DLCLOSE_MODULE_LIBRARY` removes this module's library after specialization,
  but the Zygisk framework's own injection mapping may still be observable on
  some implementations. Verify `/proc/<pid>/maps` before assuming the module
  is the source of an anonymous executable mapping.
- Some ROMs may perform or replace app-specific mounts after
  `postAppSpecialize`. If a configured target is missing or overwritten,
  inspect `/proc/<target-pid>/mountinfo` and the apply logs before changing
  paths.
- `access=app` recursively changes the mounted source tree; use only when the
  source is dedicated to NSMount and the operation is intentional.
