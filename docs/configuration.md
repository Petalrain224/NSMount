# NSMount configuration reference

## apps.conf

Path: `/data/adb/nsmount/apps.conf`

Format: `<package> <space-id>` (exactly two fields). `#` starts a comment only
at the beginning of a line or after whitespace. Duplicate package mappings are
configuration errors.

## mounts.conf

Path: `/data/adb/nsmount/spaces/<space-id>/mounts.conf`

Commands run in file order.

```conf
bind <src> <dst> [options...]
tmpfs <dst> [size=16m] [options...]
mount <src|none> <dst> -t <fstype> [-o <opts>] [options...]
umount <dst> [lazy] [recursive] [optional]
remount <dst> [ro|rw] [-o <opts>]
move <src> <dst>
propagate <dst> private|shared|slave|unbindable

mkdir <path> [uid=] [gid=] [mode=] [parents]
chown <uid>[:<gid>] <path> [recursive]
chmod <mode> <path> [recursive]
chcon <context> <path> [recursive]

exec [as=root|0|<uid>] <command>
```

`exec` runs `<command>` with `/system/bin/sh -c` inside the app's final mount
namespace. Without `as=`, it runs as root.

### Mount command options

`bind` and `tmpfs` accept `ro`, `nosuid`, `nodev`, `noexec`, `access=app`,
`uid=N`, `gid=N`, `mode=OCTAL`, and `context=auto|app|u:object_r:...`.
`tmpfs` defaults to `size=16m`. `bind` also accepts `recursive`; its options may
be separated by whitespace or commas.

Paths must be absolute, contain no whitespace, may not be `/`, and may not
contain `..`. Trailing and repeated slashes are normalized. Intermediate
symlinks such as `/data/data` are followed, but the final target of a mount may
not itself be a symlink.

`access=app` and `context=auto|app` use the exact `app_data_dir` reported by
Zygisk for the requesting launch, read that directory's UID/GID and
`security.selinux` context, then **recursively modify the mounted tree**. If the
directory is unavailable, NSMount falls back to the request UID/GID and skips
context copying. This is explicit opt-in and high risk.

### Multi-app spaces and shared tmpfs

A space has one resident holder in space namespace S. The holder creates the
shared tmpfs sources under `/mnt/nsmount/spaces/<space-id>/tmpfs/` inside S;
these mounts are propagated into every app namespace that is a slave of S.
Each app then binds the shared tmpfs source to its configured target inside its
own final mount namespace. The tmpfs source is created once and reused, so
multiple apps in the same space share its data.

Non-tmpfs commands are applied directly inside each app's final mount
namespace after specialization. This is required because Android creates
per-app mounts (for example under `/data/user/0/<pkg>`) in the app namespace
after `preAppSpecialize`; mounts made only in S would be hidden behind those
app-specific mounts.

When another app mapped to the same space starts, the configuration is replayed
in its final namespace so later Android mounts do not overwrite NSMount mounts.
Mountpoints created by NSMount are tracked per apply and a repeated target is
detached before remounting, avoiding stacked duplicate mounts. `umount` accepts
`optional` to ignore an already-absent mount.

## Space holder lifecycle

- The daemon creates one holder per space on first use.
- The holder joins the zygote mount namespace, unshares S, and makes all mounts
  in S shared. It reports an FD for S to the daemon.
- The app receives S through `preAppSpecialize`, enters S with `setns()`, then
  unshares its own namespace P and makes P a slave of S. Android may unshare
  again to P2; it remains a descendant/slave of S.
- After specialization the companion sends the app's final namespace FD to the
  daemon. The holder prepares shared tmpfs sources in S, then a short-lived
  applier enters the final app namespace and executes the configured commands
  there.
- The holder records the app PIDs registered for its space. Only after it
  observes a registered app process exit and no other registered app remains
  alive does it destroy itself.

## Security boundaries

- The daemon accepts only root peers (`SO_PEERCRED`).
- An app must be mapped in `apps.conf` before a space namespace FD is returned.
- The app process never reads `apps.conf`; the root daemon is the only
  authority. Unmapped apps receive `kNotFound` and no namespace FD.
- Bind mounts are verified with source/target `st_dev` and `st_ino`; a mismatch
  fails the command instead of silently exposing the wrong directory.
