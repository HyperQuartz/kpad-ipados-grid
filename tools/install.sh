#!/usr/bin/env bash
# One-click installer for kpad-ipados-grid via adb + KernelSU / SukiSU / Magisk.
set -euo pipefail

REPO="MakeHyperLikeIos/kpad-ipados-grid"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
PROP_VER="$(sed -n 's/^version=//p' "$ROOT/module/module.prop" 2>/dev/null | head -n 1 || true)"
TAG="${KPAD_TAG:-${PROP_VER:-v2.0.0}}"
NO_REBOOT=0

for arg in "$@"; do
  case "$arg" in
    --no-reboot) NO_REBOOT=1 ;;
    *) echo "Unknown option: $arg" >&2; exit 1 ;;
  esac
done

ZIP_NAME="kpad-ipados-grid-${TAG}.zip"
LOCAL_ZIP="$ROOT/dist/$ZIP_NAME"
ADB="${ADB:-adb}"
export MSYS_NO_PATHCONV=1

if [ ! -f "$LOCAL_ZIP" ]; then
  mkdir -p "$ROOT/dist"
  if command -v gh >/dev/null 2>&1; then
    echo "Downloading $ZIP_NAME from GitHub Release ($TAG)..."
    gh release download "$TAG" -R "$REPO" -p "$ZIP_NAME" -D "$ROOT/dist"
  elif command -v curl >/dev/null 2>&1; then
    URL="https://github.com/$REPO/releases/download/$TAG/$ZIP_NAME"
    echo "Downloading $ZIP_NAME from $URL..."
    curl -fsSL -o "$LOCAL_ZIP" "$URL"
  else
    echo "Local zip not found: $LOCAL_ZIP (install gh or curl)" >&2
    exit 1
  fi
fi

"$ADB" wait-for-device
REMOTE_ZIP="/data/local/tmp/$ZIP_NAME"
LOCAL_ZIP_HOST="$(cygpath -w "$LOCAL_ZIP" 2>/dev/null || echo "$LOCAL_ZIP")"
"$ADB" push "$LOCAL_ZIP_HOST" "$REMOTE_ZIP"
"$ADB" shell "su -c 'if [ -x /data/adb/ksud ]; then /data/adb/ksud module install \"$REMOTE_ZIP\"; elif command -v ksud >/dev/null 2>&1; then ksud module install \"$REMOTE_ZIP\"; elif command -v magisk >/dev/null 2>&1; then magisk --install-module \"$REMOTE_ZIP\"; else echo \"No ksud/magisk found\" >&2; exit 1; fi; rm -f \"$REMOTE_ZIP\"'"

if [ "$NO_REBOOT" -eq 1 ]; then
  echo "Installed $ZIP_NAME (skipping reboot due to --no-reboot)."
else
  echo "Installed $ZIP_NAME. Rebooting device..."
  "$ADB" reboot
fi
