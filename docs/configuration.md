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

### Final-namespace application

After Android finishes app specialization, the companion sends the app's final
mount namespace FD to the daemon. The daemon forks a short-lived applier that
`setns()`es into that namespace and executes the configured commands there.
This is required because Android creates per-app mounts (for example under
`/data/user/0/<pkg>`) after `preAppSpecialize`; mounts made anywhere else would
be hidden behind those app-specific mounts.

Mountpoints created by NSMount are tracked for the apply and a repeated target
is detached before remounting, avoiding stacked duplicate mounts. `umount`
accepts `optional` to ignore an already-absent mount. Each mapped app launch
runs the full configuration in its own final namespace.


## Security boundaries

- The daemon accepts only root peers (`SO_PEERCRED`).
- An app must be mapped in `apps.conf` before the daemon attaches to its final mount namespace.
- The app process never reads `apps.conf`; the root daemon is the only
  authority. Unmapped apps receive `kNotFound` and no namespace FD.
- Bind mounts are verified with source/target `st_dev` and `st_ino`; a mismatch
  fails the command instead of silently exposing the wrong directory.
