#!/bin/bash
# Install or uninstall the clean-room X1E exec shim for OrbStack on the target macOS.
# Keeps OrbStack Helper 100% untouched at its original path and preserves the original
# Apple Developer ID signed main binary as Contents/MacOS/OrbStack.real.
# Usage: bash install-orbstack-shim.sh [install|uninstall] [/usr/local/lib/x1ehv]
set -euo pipefail

ACTION="${1:-install}"
HV_ROOT="${2:-/usr/local/lib/x1ehv}"
SRC_DIR="$(cd "$(dirname "$0")" && pwd)"

MAIN_BIN="/Applications/OrbStack.app/Contents/MacOS/OrbStack"
MAIN_REAL="/Applications/OrbStack.app/Contents/MacOS/OrbStack.real"

HELPER_CONTENTS="/Applications/OrbStack.app/Contents/Frameworks/OrbStack Helper.app/Contents"
HELPER_BIN="$HELPER_CONTENTS/MacOS/OrbStack Helper"
HELPER_REAL_DIR="$HELPER_CONTENTS/MacOS-real"
HELPER_REAL_BIN="$HELPER_REAL_DIR/OrbStack Helper"
HELPER_OLD_REAL="$HELPER_CONTENTS/MacOS/OrbStack Helper.real"

restore_helper_if_needed() {
  if [ -f "$HELPER_REAL_BIN" ]; then
    mv -f "$HELPER_REAL_BIN" "$HELPER_BIN"
    rmdir "$HELPER_REAL_DIR" 2>/dev/null || true
    echo "Restored untouched $HELPER_BIN"
  elif [ -f "$HELPER_OLD_REAL" ]; then
    mv -f "$HELPER_OLD_REAL" "$HELPER_BIN"
    echo "Restored untouched $HELPER_BIN"
  fi
}

if [ "$ACTION" = "uninstall" ]; then
  restore_helper_if_needed
  if [ -f "$MAIN_REAL" ]; then
    mv -f "$MAIN_REAL" "$MAIN_BIN"
    echo "Restored original $MAIN_BIN"
  fi
  exit 0
fi

if [ ! -f "$HV_ROOT/Hypervisor.framework/Versions/A/Hypervisor" ]; then
  echo "error: $HV_ROOT/Hypervisor.framework not built yet" >&2
  exit 1
fi

restore_helper_if_needed

SHIM_BIN="$HV_ROOT/x1e_exec_shim"
clang -O2 -Wall -Wextra -arch arm64 "$SRC_DIR/x1e_exec_shim.c" -o "$SHIM_BIN"
codesign -f -s - "$SHIM_BIN" 2>/dev/null || true

if [ ! -f "$MAIN_REAL" ]; then
  mv "$MAIN_BIN" "$MAIN_REAL"
  echo "Backed up original main binary to $MAIN_REAL"
fi

install -m 0755 "$SHIM_BIN" "$MAIN_BIN"
codesign -f -s - "$MAIN_BIN" 2>/dev/null || true
echo "Installed clean-room X1E exec shim at $MAIN_BIN -> $MAIN_REAL"
