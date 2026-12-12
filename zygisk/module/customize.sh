#!/system/bin/sh
# SPDX-License-Identifier: Apache-2.0
[ "${API:-0}" -ge 30 ] || abort "Android 11 (API 30)+ is required"
case "$ARCH" in
  arm64) ABI=arm64-v8a ;;
  x64) ABI=x86_64 ;;
  *) abort "Only arm64-v8a and x86_64 are supported" ;;
esac

[ -f "$MODPATH/bin/$ABI/nsmount-daemon" ] || abort "Missing daemon for $ABI"
[ -f "$MODPATH/zygisk/$ABI.so" ] || abort "Missing Zygisk module for $ABI"

mkdir -p "$MODPATH/bin" "$MODPATH/zygisk"
cp -f "$MODPATH/bin/$ABI/nsmount-daemon" "$MODPATH/bin/nsmount-daemon" || abort "Cannot install daemon"
chmod 0755 "$MODPATH/bin/nsmount-daemon"

if command -v set_perm >/dev/null 2>&1; then
  set_perm_recursive "$MODPATH" 0 0 0755 0644 u:object_r:system_file:s0
  set_perm "$MODPATH/bin/nsmount-daemon" 0 0 0755 u:object_r:system_file:s0
  set_perm "$MODPATH/service.sh" 0 0 0755 u:object_r:system_file:s0
  set_perm "$MODPATH/post-fs-data.sh" 0 0 0755 u:object_r:system_file:s0
  set_perm "$MODPATH/uninstall.sh" 0 0 0755 u:object_r:system_file:s0
fi

mkdir -p /data/adb/nsmount/spaces
chmod 0700 /data/adb/nsmount /data/adb/nsmount/spaces
[ -f /data/adb/nsmount/apps.conf ] || : > /data/adb/nsmount/apps.conf
chmod 0600 /data/adb/nsmount/apps.conf

ui_print "NSMount Manager installed."
ui_print "Create spaces and app mappings in the manager app."
ui_print "Root is required; target apps must not be excluded from Zygisk."
