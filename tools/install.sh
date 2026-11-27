#!/usr/bin/env bash
# One-click installer for kpad-ipados-grid via adb + KernelSU / SukiSU.
set -euo pipefail

REPO="MakeHyperLikeIos/kpad-ipados-grid"
TAG="${KPAD_TAG:-v1.0.0}"
ZIP_NAME="kpad-ipados-grid-${TAG}.zip"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
LOCAL_ZIP="$ROOT/dist/$ZIP_NAME"
ADB="${ADB:-adb}"
export MSYS_NO_PATHCONV=1

if [ ! -f "$LOCAL_ZIP" ]; then
  mkdir -p "$ROOT/dist"
  if command -v gh >/dev/null 2>&1; then
    echo "Downloading $ZIP_NAME from GitHub Release ($TAG)..."
    gh release download "$TAG" -R "$REPO" -p "$ZIP_NAME" -D "$ROOT/dist"
  else
    echo "Local zip not found: $LOCAL_ZIP" >&2
    echo "Please download $ZIP_NAME from https://github.com/$REPO/releases/tag/$TAG or install gh CLI." >&2
    exit 1
  fi
fi

"$ADB" wait-for-device
"$ADB" push "$LOCAL_ZIP" "/sdcard/Download/$ZIP_NAME"
"$ADB" shell "su -c 'ksud module install /sdcard/Download/$ZIP_NAME'"
echo "Installed $ZIP_NAME. Rebooting device..."
"$ADB" reboot
