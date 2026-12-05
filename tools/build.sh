#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
WITH_TESTS=0
for arg in "$@"; do
  case "$arg" in
    --with-tests) WITH_TESTS=1 ;;
    *) echo "Unknown option: $arg" >&2; exit 1 ;;
  esac
done

detect_ndk() {
  if [ -n "${ANDROID_NDK_HOME:-}" ] && [ -d "$ANDROID_NDK_HOME" ]; then
    echo "$ANDROID_NDK_HOME"
    return 0
  fi
  for base in "${ANDROID_HOME:-}/ndk" "${ANDROID_SDK_ROOT:-}/ndk" "/d/Harness/Android/Sdk/ndk" "$HOME/Android/Sdk/ndk"; do
    [ -d "$base" ] || continue
    local cand
    cand="$(ls -1d "$base"/* 2>/dev/null | sort -V | tail -n 1 || true)"
    if [ -n "$cand" ] && [ -d "$cand" ]; then
      echo "$cand"
      return 0
    fi
  done
  return 1
}

NDK="$(detect_ndk || true)"
[ -n "$NDK" ] || { echo "ANDROID_NDK_HOME not set and NDK not found" >&2; exit 1; }

NDKBIN=""
for tag in windows-x86_64 linux-x86_64 darwin-arm64 darwin-x86_64; do
  if [ -d "$NDK/toolchains/llvm/prebuilt/$tag/bin" ]; then
    NDKBIN="$NDK/toolchains/llvm/prebuilt/$tag/bin"
    break
  fi
done
[ -n "$NDKBIN" ] || { echo "LLVM prebuilt toolchain not found under $NDK" >&2; exit 1; }

if [ -x "$NDKBIN/clang++.exe" ]; then
  CXX="$NDKBIN/clang++.exe"
  STRIP="$NDKBIN/llvm-strip.exe"
else
  CXX="$NDKBIN/clang++"
  STRIP="$NDKBIN/llvm-strip"
fi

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
  "$ROOT/src/split_layout.cpp" \
  "$ROOT/src/dart_scanner.cpp" \
  -o "$ROOT/build/lib/arm64-v8a/libkpad_hyos.so" \
  -llog -static-libstdc++ \
  -Wl,--gc-sections -Wl,--no-undefined

"$STRIP" --strip-unneeded "$ROOT/build/lib/arm64-v8a/libkpad_hyos.so"
echo "built: $ROOT/build/lib/arm64-v8a/libkpad_hyos.so (engine staged separately)"

if [ "$WITH_TESTS" -eq 1 ]; then
  "$CXX" \
    --target=aarch64-linux-android26 \
    -O2 -std=c++17 -Wall -Wextra \
    -I"$ROOT/src" \
    "$ROOT/tools/test_scanner.cpp" \
    "$ROOT/src/dart_scanner.cpp" \
    -o "$ROOT/build/test_scanner_arm64" \
    -static-libstdc++
  echo "built: $ROOT/build/test_scanner_arm64"
fi
