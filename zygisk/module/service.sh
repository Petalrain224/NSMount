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

  mkdir -p "$DATA_ROOT/spaces"
  chmod 0700 "$DATA_ROOT" "$DATA_ROOT/spaces"
  [ -f "$APPS_CONF" ] || : > "$APPS_CONF"
  chmod 0600 "$APPS_CONF"

  LOG="$DATA_ROOT/daemon.log"
  if ! pidof nsmount-daemon >/dev/null 2>&1; then
    "$MODDIR/bin/nsmount-daemon" --data-root "$DATA_ROOT" --socket nsmount \
      --log-file "$LOG" </dev/null >>"$LOG" 2>&1 &
  fi
) </dev/null >/dev/null 2>&1 &
