#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
NATIVE_OUT="${NATIVE_OUT:-$ROOT_DIR/build/native}"
DIST_DIR="${DIST_DIR:-$ROOT_DIR/dist}"
STAGE="$DIST_DIR/nsmount-module"

if [[ ! -d "$NATIVE_OUT/bin" || ! -d "$NATIVE_OUT/zygisk" ]]; then
  echo "native outputs not found; run scripts/build-native.sh first" >&2
  exit 1
fi

rm -rf "$STAGE"
mkdir -p "$STAGE/bin" "$STAGE/zygisk"
cp "$ROOT_DIR/zygisk/module/module.prop" "$STAGE/"
cp "$ROOT_DIR/zygisk/module/customize.sh" "$STAGE/"
cp "$ROOT_DIR/zygisk/module/service.sh" "$STAGE/"
cp "$ROOT_DIR/zygisk/module/post-fs-data.sh" "$STAGE/"
cp "$ROOT_DIR/zygisk/module/uninstall.sh" "$STAGE/"
cp "$ROOT_DIR/zygisk/module/sepolicy.rule" "$STAGE/"
cp -R "$NATIVE_OUT/bin/." "$STAGE/bin/"
cp -R "$NATIVE_OUT/zygisk/." "$STAGE/zygisk/"
chmod 0755 "$STAGE/customize.sh" "$STAGE/service.sh" "$STAGE/post-fs-data.sh" "$STAGE/uninstall.sh"

(
  cd "$STAGE"
  rm -f "$DIST_DIR/nsmount-module.zip"
  zip -qr "$DIST_DIR/nsmount-module.zip" .
)
echo "module zip: $DIST_DIR/nsmount-module.zip"
