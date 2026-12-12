# NSMount configuration reference

## apps.conf

Path: `/data/adb/nsmount/apps.conf`

Format: `<package> <space-id>` (exactly two fields). `#` starts a comment only
at the beginning of a line or after whitespace. Duplicate package mappings are
configuration errors.

## mounts.conf

Path: `/data/adb/nsmount/spaces/<space-id>/mounts.conf`

```conf
bind <source> <target> [options...]
tmpfs <target> <size> [options...]
```

Both source and target must be absolute safe paths. Paths are normalized by
removing trailing and repeated slashes. The daemon creates missing target
directories (or a regular target file for a file bind). Intermediate symlinks
such as `/data/data -> /data/user/0` are followed; the final target may not be a
symlink.

Options:

| Option | Applies to | Meaning |
|---|---|---|
| `ro` | all | remount the target read-only after setup |
| `nosuid` / `nodev` / `noexec` | tmpfs | mount flags |
| `recursive` | bind | use `MS_REC` |
| `access=app` | all | copy the requesting app's data-dir UID/GID/context and apply recursively |
| `uid=N` / `gid=N` | all | explicit ownership override |
| `mode=OCTAL` | all | explicit permission override |
| `context=auto` / `context=app` | all | copy first mapped app's SELinux context |
| `context=u:object_r:...` | all | explicit SELinux context |

Changing `mounts.conf` changes the holder's configuration signature. The next
namespace request rebuilds that space's holder. Running target apps must be
force-stopped to enter the rebuilt namespace.

## Security boundaries

- The daemon accepts only root peers (`SO_PEERCRED`).
- The protocol has no arbitrary-path or command operation.
- An app must be mapped in `apps.conf` before any namespace FD is returned.
- The app process does not read `apps.conf`; the root daemon is the only
  authority. Unmapped apps receive `kNotFound` and no namespace FD.
- All mounts are performed after `unshare(CLONE_NEWNS)` and
  `mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL)` in the holder.
