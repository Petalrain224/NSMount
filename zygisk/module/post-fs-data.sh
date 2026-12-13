#!/system/bin/sh
# SPDX-License-Identifier: Apache-2.0
MODDIR=${0%/*}
[ -e "$MODDIR/disable" ] && exit 0
[ -e "$MODDIR/remove" ] && exit 0
umask 077

DATA_ROOT=/data/adb/nsmount
APPS_CONF="$DATA_ROOT/apps.conf"
SNAPSHOT_NAME=mapped_packages.conf

mkdir -p "$DATA_ROOT/spaces"
chmod 0700 "$DATA_ROOT" "$DATA_ROOT/spaces"
[ -f "$APPS_CONF" ] || : > "$APPS_CONF"
chmod 0600 "$APPS_CONF"

write_snapshot() {
  target="$1"
  target_dir=${target%/*}
  tmp="$target_dir/.$SNAPSHOT_NAME.tmp.$$"
  [ -d "$target_dir" ] || return 1
  awk 'BEGIN { FS="[ \t]+" } /^[ \t]*#/ { next } NF >= 2 && $1 !~ /^#/ { print $1 }' \
    "$APPS_CONF" > "$tmp" || { rm -f "$tmp"; return 1; }
  chown 0:0 "$tmp" 2>/dev/null || true
  chmod 0644 "$tmp" || { rm -f "$tmp"; return 1; }
  if command -v chcon >/dev/null 2>&1; then
    chcon u:object_r:system_file:s0 "$tmp" 2>/dev/null || true
  fi
  mv -f "$tmp" "$target" || { rm -f "$tmp"; return 1; }
}

# Keep the readable Zygisk pre-filter snapshot in sync in both the API module
# location and the root-owned data fallback location.
write_snapshot "$DATA_ROOT/$SNAPSHOT_NAME" || true
chmod 0755 "$MODDIR" 2>/dev/null || true
chown 0:0 "$MODDIR" 2>/dev/null || true
if command -v chcon >/dev/null 2>&1; then
  chcon u:object_r:system_file:s0 "$MODDIR" 2>/dev/null || true
fi
write_snapshot "$MODDIR/$SNAPSHOT_NAME" || true

exit 0
