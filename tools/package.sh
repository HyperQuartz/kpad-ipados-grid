#!/usr/bin/env bash
# Assemble the KernelSU module zip from module/ + build/ into dist/ with proper POSIX permissions.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
VERSION="$(sed -n 's/^version=//p' "$ROOT/module/module.prop" | head -n 1)"
OUT="$ROOT/dist/kpad-ipados-grid-${VERSION}.zip"
mkdir -p "$ROOT/dist"

PY=""
for cand in python python3 "/d/Harness/Python/python.exe"; do
  if command -v "$cand" >/dev/null 2>&1; then
    PY="$cand"
    break
  fi
done

if [ -n "$PY" ]; then
  ROOT_W="$(cygpath -w "$ROOT" 2>/dev/null || echo "$ROOT")"
  OUT_W="$(cygpath -w "$OUT" 2>/dev/null || echo "$OUT")"
  "$PY" - "$ROOT_W" "$OUT_W" "$VERSION" <<'PYEOF'
import hashlib, os, sys, zipfile
from pathlib import Path

root = Path(sys.argv[1])
out = Path(sys.argv[2])
version = sys.argv[3]

files = [
    ("module.prop", root / "module" / "module.prop", 0o644),
    ("zn_modules.txt", root / "module" / "zn_modules.txt", 0o644),
    ("customize.sh", root / "module" / "customize.sh", 0o644),
    ("post-fs-data.sh", root / "module" / "post-fs-data.sh", 0o755),
    ("uninstall.sh", root / "module" / "uninstall.sh", 0o755),
    ("lib/arm64-v8a/libkpad_hyos.so", root / "build" / "lib" / "arm64-v8a" / "libkpad_hyos.so", 0o644),
    ("system/lib64/libHyperCeilerNative.so", root / "build" / "hc" / "libHyperCeilerNative.so.bin", 0o644),
]

with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED, compresslevel=6) as zf:
    for rel, src, mode in files:
        if not src.is_file():
            raise SystemExit(f"missing required file: {src}")
        info = zipfile.ZipInfo.from_file(src, rel)
        info.external_attr = (mode & 0o7777) << 16
        data = src.read_bytes()
        if rel.endswith(".sh"):
            data = data.replace(b"\r\n", b"\n")
        zf.writestr(info, data)

h = hashlib.sha256(out.read_bytes()).hexdigest()
print(f"packaged: {out} (module version {version}, size={out.stat().st_size}, sha256={h})")
with zipfile.ZipFile(out) as zf:
    for info in zf.infolist():
        print(f"  {info.filename}\t{info.file_size}\t{oct(info.external_attr >> 16)}")
PYEOF
else
  STAGE="$(mktemp -d)"
  trap 'rm -rf "$STAGE"' EXIT
  mkdir -p "$STAGE/lib/arm64-v8a" "$STAGE/system/lib64"
  cp "$ROOT/module/module.prop" "$ROOT/module/zn_modules.txt" "$ROOT/module/customize.sh" "$ROOT/module/post-fs-data.sh" "$ROOT/module/uninstall.sh" "$STAGE/"
  cp "$ROOT/build/lib/arm64-v8a/libkpad_hyos.so" "$STAGE/lib/arm64-v8a/"
  cp "$ROOT/build/hc/libHyperCeilerNative.so.bin" "$STAGE/system/lib64/libHyperCeilerNative.so"
  rm -f "$OUT"
  7z a -tzip "$(cygpath -w "$OUT")" "$(cygpath -w "$STAGE")\\*" >/dev/null
  echo "packaged: $OUT (module version $VERSION)"
fi
