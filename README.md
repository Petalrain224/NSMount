# NSMount

NSMount is a root/Zygisk mount-namespace manager. A **space** is a named set of
mount rules. Each mapped app gets a private holder namespace built from that
app's current mount view, and enters it during Zygisk `preAppSpecialize`. The
app process never reads the root-only configuration itself: the root companion
and daemon re-check every request. Unmapped apps receive `kNotFound`, no
namespace FD, and no NSMount mounts.

## Design

- `nsmount-daemon` owns holder lifecycle and serves a root-only abstract Unix
  socket (`@nsmount`).
- The app opens `/proc/self/ns/mnt` in `preAppSpecialize` and sends it through
  the root companion to the daemon. The daemon checks `apps.conf` and starts a
  holder keyed by `(space-id, package, uid)`.
- The holder first calls `setns()` on the requester's namespace FD, then calls
  `unshare(CLONE_NEWNS)`, makes `/` private, applies that space's `mounts.conf`,
  and sleeps. Cloning the requester's own view keeps app-data paths tied to the
  dentries the app actually sees.
- The daemon passes `/proc/<holder>/ns/mnt` to the Zygisk companion with
  `SCM_RIGHTS`; the companion forwards the same FD to the app process.
- The app process calls `setns(fd, CLONE_NEWNS)` and closes the FD.
- After every bind mount, the holder verifies `st_dev`/`st_ino` at the target to
  detect a mount that did not become visible.
- NSMount does not install hooks and requests
  `DLCLOSE_MODULE_LIBRARY`, so Zygisk can unmap the module after
  specialization instead of leaving its library resident in the target.
- Stopping the daemon terminates holders. Their private namespaces and mounts
  are released by the kernel; NSMount never performs a global umount.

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

Holders are per app/UID even when several apps map to the same space. Each
requester therefore resolves `access=app` against its own data directory and
gets an isolated clone of its own mount view. The configured mount rules are
still shared by the whole space.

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
4. Map app A to one space and app B to the other in `apps.conf`.
5. Force-stop and start A. Check `cat /proc/<A-pid>/mountinfo`.
6. Start an unmapped app C and verify its mountinfo contains no NSMount mount.
7. Stop the daemon and verify no global mounts remain.

Configuration changes retire every holder in that space lazily on the next
request. Already running apps stay in their old namespace until force-stopped.

## Device diagnostics

After force-stopping and starting a mapped app:

```bash
# App-side decisions, companion forwarding, and setns results
adb logcat -d -s NSMount

# Daemon-side authorization and holder/mount errors
adb shell su -c 'tail -n 200 /data/adb/nsmount/daemon.log'

# Confirm the target entered a different mount namespace and can see mounts
adb shell su -c 'cat /proc/<target-pid>/mountinfo'
adb shell su -c 'readlink /proc/<target-pid>/ns/mnt'
adb shell su -c 'readlink /proc/1/ns/mnt'
```

An unmapped app should log `package is not mapped` and its mountinfo must not
contain the configured NSMount targets.

## Known device risks

- `setns` from a Zygisk callback depends on capabilities still being available
  on the target Android/Zygisk implementation. A failure is logged as
  `setns failed` with the errno text.
- SELinux policy must permit the companion/daemon/SCM_RIGHTS path on the device.
- `DLCLOSE_MODULE_LIBRARY` removes this module's library after specialization,
  but the Zygisk framework's own injection mapping may still be observable on
  some implementations. Verify `/proc/<pid>/maps` before assuming the module
  is the source of an anonymous executable mapping.
- The holder currently clones the app mount namespace as seen in
  `preAppSpecialize`. If a ROM creates or replaces app-data mounts after that
  callback, the holder may not observe the final layout. In that case, inspect
  `/proc/<target-pid>/mountinfo` and the holder log before changing paths; a
  post-specialization apply phase may be required.
- `access=app` recursively changes the mounted source tree; use only when the
  source is dedicated to NSMount and the operation is intentional.
