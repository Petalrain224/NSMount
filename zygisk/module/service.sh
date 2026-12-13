#!/system/bin/sh
# SPDX-License-Identifier: Apache-2.0
MODDIR=${0%/*}
[ -e "$MODDIR/disable" ] && exit 0
[ -e "$MODDIR/remove" ] && exit 0

(
  umask 077
  while [ "$(getprop sys.boot_completed)" != 1 ]; do sleep 2; done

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

  # Write both locations. The Zygisk pre-filter tries the API module directory
  # first and falls back to these absolute paths when the API/FD is unavailable.
  write_snapshot "$DATA_ROOT/$SNAPSHOT_NAME" || true
  chmod 0755 "$MODDIR" 2>/dev/null || true
  chown 0:0 "$MODDIR" 2>/dev/null || true
  if command -v chcon >/dev/null 2>&1; then
    chcon u:object_r:system_file:s0 "$MODDIR" 2>/dev/null || true
  fi
  write_snapshot "$MODDIR/$SNAPSHOT_NAME" || true

  LOG="$DATA_ROOT/daemon.log"
  if ! pidof nsmount-daemon >/dev/null 2>&1; then
    "$MODDIR/bin/nsmount-daemon" --data-root "$DATA_ROOT" --socket nsmount \
      --log-file "$LOG" </dev/null >>"$LOG" 2>&1 &
  fi
) </dev/null >/dev/null 2>&1 &
