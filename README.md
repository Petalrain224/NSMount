# NSMount

[English](README.md) | [简体中文](README.zh-CN.md)

NSMount is a root/Zygisk mount-namespace manager. A **space** is a named set of
mount rules. This branch keeps the resident space-holder design: when a mapped
app starts, NSMount waits until Android has finished app specialization, then
applies the space's mount rules inside the holder's shared space namespace and
relies on mount propagation to deliver them into the app's final private mount
namespace. The app process never reads the root-only configuration itself: the
root companion and daemon re-check every request. Unmapped apps receive
`kNotFound`, no namespace FD, and no NSMount mounts.

## Design

- `nsmount-daemon` owns the root-only abstract Unix socket (`@nsmount`) and
  reads `apps.conf` authoritatively on every request.
- The daemon keeps one resident **space holder** per space. On first use it
  forks the holder, which joins the zygote mount namespace, unshares space
  namespace S, makes every mount in S shared, and reports an FD for S back to
  the daemon. The holder then waits for mount-apply commands over IPC.
- In Zygisk `preAppSpecialize`, the module resolves the package through the root
  companion. For a mapped package the daemon returns S's FD. The app calls
  `setns()` into S, `unshare()`s its own namespace P, and makes P a slave of S.
  Android may unshare again to P2; P2 remains a slave descendant of S.
- In `postAppSpecialize`, the app signals the companion and blocks. The companion
  sends `kApplyNamespace` to the daemon, which asks the space holder to run the
  space's `mounts.conf` commands in S. Shared propagation delivers the mounts to
  the app's final namespace; the result is returned to the blocked app.
- The holder records app PIDs when they start. When it observes a registered app
  exit and no registered app remains alive, it destroys its space namespace.
  With multiple apps in one space, later launches replay the configuration while
  skipping `tmpfs` commands, preserving tmpfs data and reasserting mounts that
  Android specialization may have covered.
- The module installs no hooks and requests `DLCLOSE_MODULE_LIBRARY`, so Zygisk
  can unmap the module after specialization instead of leaving its library
  resident in the target.
- NSMount never performs global unmounts. Mounts live in holder-owned space
  namespaces and the apps' slave namespaces; they are released when those
  namespaces are gone.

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
bind /data/local/tmp/nsmount-src /mnt/nsmount/src ro recursive
tmpfs /mnt/nsmount/cache size=64m nosuid nodev noexec mode=0770
mount none /mnt/nsmount/tmp -t tmpfs -o size=32m
umount /mnt/nsmount/old lazy optional
remount /mnt/nsmount/src ro
move /mnt/nsmount/a /mnt/nsmount/b
propagate /mnt/nsmount shared
mkdir /mnt/nsmount/dir uid=1000 gid=1000 mode=0770 parents
chown 1000:1000 /mnt/nsmount/dir recursive
chmod 0755 /mnt/nsmount/dir recursive
chcon u:object_r:app_data_file:s0 /mnt/nsmount/dir
exec as=0 echo ready
```

See [docs/configuration.md](docs/configuration.md) for the complete command and
option reference. `exec` runs commands through `/system/bin/sh`.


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

# Daemon-side authorization, mapping resolution, holder, and mount errors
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

- Mounts in this branch are created in the holder's shared space namespace S
  and rely on propagation into the app's final namespace. Android creates
  app-specific private mounts after `preAppSpecialize`, including the tmpfs on
  `/data/user` and the `/data/user/<uid>/<pkg>` bind mount. Those mounts are
  private, so a later mount created in S can land below them and be hidden. For
  targets inside an app's private directory, use the final-namespace apply path
  on `main` instead.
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
