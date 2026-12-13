#!/system/bin/sh
# SPDX-License-Identifier: Apache-2.0
MODDIR=${0%/*}
[ -e "$MODDIR/disable" ] && exit 0
[ -e "$MODDIR/remove" ] && exit 0

(
  umask 077
  while [ "$(getprop sys.boot_completed)" != 1 ]; do sleep 2; done

  mkdir -p /data/adb/nsmount/spaces
  chmod 0700 /data/adb/nsmount /data/adb/nsmount/spaces
  [ -f /data/adb/nsmount/apps.conf ] || : > /data/adb/nsmount/apps.conf
  chmod 0600 /data/adb/nsmount/apps.conf

  SNAPSHOT="$MODDIR/mapped_packages.conf"
  SNAPSHOT_TMP="$MODDIR/.mapped_packages.conf.tmp"
  if [ -f /data/adb/nsmount/apps.conf ]; then
    awk 'BEGIN { FS="[ \t]+" } /^[ \t]*#/ { next } NF >= 2 && $1 !~ /^#/ { print $1 }' \
      /data/adb/nsmount/apps.conf > "$SNAPSHOT_TMP" || : > "$SNAPSHOT_TMP"
  else
    : > "$SNAPSHOT_TMP"
  fi
  chmod 0644 "$SNAPSHOT_TMP"
  if command -v chcon >/dev/null 2>&1; then
    chcon u:object_r:system_file:s0 "$SNAPSHOT_TMP" 2>/dev/null || true
  fi
  mv -f "$SNAPSHOT_TMP" "$SNAPSHOT"

  LOG=/data/adb/nsmount/daemon.log
  if ! pidof nsmount-daemon >/dev/null 2>&1; then
    "$MODDIR/bin/nsmount-daemon" --data-root /data/adb/nsmount --socket nsmount \
      --log-file "$LOG" </dev/null >>"$LOG" 2>&1 &
  fi
) </dev/null >/dev/null 2>&1 &
