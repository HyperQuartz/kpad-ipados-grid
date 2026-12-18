#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
WITH_TESTS=0
DO_PACKAGE=0
for arg in "$@"; do
  case "$arg" in
    --with-tests) WITH_TESTS=1 ;;
    --package) DO_PACKAGE=1 ;;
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
  READELF="$NDKBIN/llvm-readelf.exe"
  NM="$NDKBIN/llvm-nm.exe"
else
  CXX="$NDKBIN/clang++"
  STRIP="$NDKBIN/llvm-strip"
  READELF="$NDKBIN/llvm-readelf"
  NM="$NDKBIN/llvm-nm"
fi

mkdir -p "$ROOT/build/lib/arm64-v8a"
cd "$ROOT"

"$CXX" \
  --target=aarch64-linux-android26 \
  -shared -fPIC -O3 -flto -std=c++17 \
  -fno-exceptions -fno-rtti \
  -fomit-frame-pointer -fno-unwind-tables -fno-asynchronous-unwind-tables \
  -fmerge-all-constants \
  -fvisibility=hidden -fvisibility-inlines-hidden \
  -ffunction-sections -fdata-sections \
  -Wall -Wextra \
  -I"$ROOT/src" \
  "$ROOT/src/hyos_probe.cpp" \
  "$ROOT/src/split_layout.cpp" \
  "$ROOT/src/dart_scanner.cpp" \
  -o "$ROOT/build/lib/arm64-v8a/libkpad_hyos.so" \
  -llog -static-libstdc++ \
  -Wl,--lto-O3 -Wl,-O2 -Wl,--as-needed \
  -Wl,--gc-sections -Wl,--icf=safe -Wl,--exclude-libs,ALL \
  -Wl,-z,relro -Wl,-z,now -Wl,--pack-dyn-relocs=android -Wl,--build-id=none \
  -Wl,-z,max-page-size=16384 -Wl,--version-script="$ROOT/src/exports.map" -Wl,--no-undefined

"$STRIP" --strip-all --remove-section=.comment "$ROOT/build/lib/arm64-v8a/libkpad_hyos.so"
echo "built: $ROOT/build/lib/arm64-v8a/libkpad_hyos.so ($(stat -c %s "$ROOT/build/lib/arm64-v8a/libkpad_hyos.so") bytes)"

if [ -x "$NM" ]; then
  EXPORTS="$("$NM" -D --defined-only "$ROOT/build/lib/arm64-v8a/libkpad_hyos.so" | awk '{print $NF}' | tr '\n' ',' | sed 's/,$//')"
  [ "$EXPORTS" = "zn_module" ] || { echo "ELF export check failed: $EXPORTS" >&2; exit 1; }
fi
if [ -x "$READELF" ]; then
  "$READELF" -l "$ROOT/build/lib/arm64-v8a/libkpad_hyos.so" | awk '/LOAD/ { align=$NF; if (strtonum(align) < 16384) { print "BAD ALIGN: " $0 > "/dev/stderr"; exit 1 } }'
fi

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

if [ "$DO_PACKAGE" -eq 1 ]; then
  exec bash "$ROOT/tools/package.sh"
fi
