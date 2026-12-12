#!/system/bin/sh
# SPDX-License-Identifier: Apache-2.0
MODDIR=${0%/*}
[ -e "$MODDIR/disable" ] && exit 0
[ -e "$MODDIR/remove" ] && exit 0
umask 077
mkdir -p /data/adb/nsmount/spaces
chmod 0700 /data/adb/nsmount /data/adb/nsmount/spaces
[ -f /data/adb/nsmount/apps.conf ] || : > /data/adb/nsmount/apps.conf
chmod 0600 /data/adb/nsmount/apps.conf
exit 0
