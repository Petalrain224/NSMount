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

  LOG=/data/adb/nsmount/daemon.log
  if [ -f "$LOG" ] && [ "$(wc -c < "$LOG")" -gt 262144 ]; then
    tail -c 131072 "$LOG" > "$LOG.tmp" && mv -f "$LOG.tmp" "$LOG"
  fi

  if ! pidof nsmount-daemon >/dev/null 2>&1; then
    "$MODDIR/bin/nsmount-daemon" --data-root /data/adb/nsmount --socket nsmount \
      </dev/null >>"$LOG" 2>&1 &
  fi
) </dev/null >/dev/null 2>&1 &
