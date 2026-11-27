#!/usr/bin/env bash
# Assemble the KernelSU module zip from module/ + build/ into dist/.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"

STAGE="$(mktemp -d)"
trap 'rm -rf "$STAGE"' EXIT

mkdir -p "$STAGE/lib/arm64-v8a" "$STAGE/system/lib64"
cp "$ROOT/module/module.prop" "$ROOT/module/zn_modules.txt" "$ROOT/module/post-fs-data.sh" "$STAGE/"
cp "$ROOT/build/lib/arm64-v8a/libkpad_hyos.so" "$STAGE/lib/arm64-v8a/"
# Late-loader fallback + diagnostics; the spawner stage uses the embedded copy.
cp "$ROOT/build/hc/libHyperCeilerNative.so.bin" "$STAGE/system/lib64/libHyperCeilerNative.so"

VERSION="$(sed -n 's/^version=//p' "$ROOT/module/module.prop")"
OUT="$ROOT/dist/kpad-ipados-grid-${VERSION}.zip"

mkdir -p "$ROOT/dist"
rm -f "$OUT"
# ⚠️ 7z under Git Bash needs Windows-style paths or it silently writes 0-byte
# archives (global rule); convert with cygpath.
STAGE_W="$(cygpath -w "$STAGE")"
OUT_W="$(cygpath -w "$OUT")"
7z a -tzip "$OUT_W" "$STAGE_W\\*" >/dev/null

echo "packaged: $OUT (module version $VERSION)"
7z l "$(cygpath -w "$OUT")" | tail -12
