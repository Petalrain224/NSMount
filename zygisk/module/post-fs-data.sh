#!/system/bin/sh
# SPDX-License-Identifier: Apache-2.0
MODDIR=${0%/*}
[ -e "$MODDIR/disable" ] && exit 0
[ -e "$MODDIR/remove" ] && exit 0
umask 077

DATA_ROOT=/data/adb/nsmount
APPS_CONF="$DATA_ROOT/apps.conf"

mkdir -p "$DATA_ROOT/spaces"
chmod 0700 "$DATA_ROOT" "$DATA_ROOT/spaces"
[ -f "$APPS_CONF" ] || : > "$APPS_CONF"
chmod 0600 "$APPS_CONF"

exit 0
