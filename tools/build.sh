#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
NDK="${ANDROID_NDK_HOME:?Set ANDROID_NDK_HOME to your Android NDK path}"
NDKBIN="$NDK/toolchains/llvm/prebuilt/windows-x86_64/bin"
CXX="$NDKBIN/clang++.exe"
STRIP="$NDKBIN/llvm-strip.exe"

# HyperCeiler engine: embedded into libkpad_hyos.so via .incbin.
# v17-verified build (md5 54c7ae11..., extracted from the v17 zip). The
# build/hc/libHyperCeilerNative.so rebuild (ad30f63f after strip) made the
# launcher crash-loop on 2026-11-20 — do not embed it until the difference is
# understood. llvm-strip on the already-stripped blob is a no-op guard.
HC_RAW="${HC_ENGINE_SRC:-$ROOT/build/hc/libHyperCeilerNative.v17ok.so}"
HC_BIN="$ROOT/build/hc/libHyperCeilerNative.so.bin"
if [ ! -f "$HC_RAW" ]; then
  echo "engine missing: $HC_RAW (build it in third_party/HyperCeiler first)" >&2
  exit 1
fi
"$STRIP" --strip-debug -o "$HC_BIN" "$HC_RAW"
HC_SIZE="$(stat -c %s "$HC_BIN")"
HC_MD5="$(md5sum "$HC_BIN" | cut -d' ' -f1)"
if [ "$HC_SIZE" -lt 1000000 ]; then
  echo "stripped engine suspiciously small: $HC_SIZE bytes" >&2
  exit 1
fi
echo "engine: $HC_BIN ($HC_SIZE bytes, md5 $HC_MD5)"

mkdir -p "$ROOT/build/lib/arm64-v8a"

cd "$ROOT"

"$CXX" \
  --target=aarch64-linux-android26 \
  -shared -fPIC -O2 -std=c++17 \
  -ffunction-sections -fdata-sections \
  -Wall -Wextra \
  -I"$ROOT/src" \
  "$ROOT/src/hyos_probe.cpp" \
  -o "$ROOT/build/lib/arm64-v8a/libkpad_hyos.so" \
  -llog -static-libstdc++ \
  -Wl,--gc-sections -Wl,--no-undefined

"$STRIP" --strip-unneeded "$ROOT/build/lib/arm64-v8a/libkpad_hyos.so"

echo "built: $ROOT/build/lib/arm64-v8a/libkpad_hyos.so (engine staged separately)"
