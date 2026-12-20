#!/usr/bin/env bash
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
DEST="${1:-/Applications}"
LAUNCH=0
for arg in "$@"; do
  if [[ "$arg" == "--launch" ]]; then LAUNCH=1; fi
done
if [[ "$DEST" == "--launch" ]]; then DEST=/Applications; fi

APP="$ROOT/build/rounded-corners/X1ERoundedCorners.app"
if [[ ! -d "$APP" ]]; then
  "$HERE/build.sh"
fi

TARGET="$DEST/X1ERoundedCorners.app"
SUDO=""
if [[ ! -w "$DEST" ]]; then
  SUDO="sudo"
fi
pkill -f "X1ERoundedCorners.app/Contents/MacOS/X1ERoundedCorners" 2>/dev/null || true
$SUDO rm -rf "$TARGET"
$SUDO mkdir -p "$DEST"
$SUDO cp -R "$APP" "$TARGET"
$SUDO xattr -dr com.apple.quarantine "$TARGET" 2>/dev/null || true
codesign --verify --strict "$TARGET"
if [[ "$LAUNCH" == "1" ]]; then
  open "$TARGET"
fi
echo "$TARGET"
