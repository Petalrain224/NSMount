#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT_DIR="${NATIVE_OUT:-$ROOT_DIR/build/native}"
NDK="${ANDROID_NDK_HOME:-${ANDROID_NDK_ROOT:-${ANDROID_NDK:-}}}"
ABIS="${ABIS:-arm64-v8a x86_64}"
API_LEVEL="${ANDROID_PLATFORM:-android-30}"

if [[ -z "$NDK" || ! -f "$NDK/build/cmake/android.toolchain.cmake" ]]; then
  echo "ANDROID_NDK_HOME/ANDROID_NDK_ROOT must point to an Android NDK" >&2
  exit 1
fi

rm -rf "$OUT_DIR"
mkdir -p "$OUT_DIR/bin" "$OUT_DIR/zygisk"

for abi in $ABIS; do
  echo "==> building $abi"
  daemon_build="$ROOT_DIR/build/native-build/daemon-$abi"
  zygisk_build="$ROOT_DIR/build/native-build/zygisk-$abi"

  cmake -S "$ROOT_DIR/daemon" -B "$daemon_build" \
    -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" \
    -DANDROID_ABI="$abi" \
    -DANDROID_PLATFORM="$API_LEVEL" \
    -DCMAKE_BUILD_TYPE=Release
  cmake --build "$daemon_build" --parallel

  cmake -S "$ROOT_DIR/zygisk" -B "$zygisk_build" \
    -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" \
    -DANDROID_ABI="$abi" \
    -DANDROID_PLATFORM="$API_LEVEL" \
    -DCMAKE_BUILD_TYPE=Release
  cmake --build "$zygisk_build" --parallel

  mkdir -p "$OUT_DIR/bin/$abi"
  cp "$daemon_build/nsmount-daemon" "$OUT_DIR/bin/$abi/nsmount-daemon"
  cp "$zygisk_build/nsmount-zygisk.so" "$OUT_DIR/zygisk/$abi.so"
done

echo "native outputs: $OUT_DIR"
