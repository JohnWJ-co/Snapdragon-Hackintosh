#!/bin/bash
# Build clean-room Hypervisor.framework dylib on macOS target from tools/stage0-el2/hvlib/.
# Usage (on target macOS): bash build-framework-macos.sh [/usr/local/lib/x1ehv]
set -euo pipefail
SRC_DIR="$(cd "$(dirname "$0")" && pwd)"
OUT_ROOT="${1:-/usr/local/lib/x1ehv}"
FW="$OUT_ROOT/Hypervisor.framework"
VER="$FW/Versions/A"

mkdir -p "$VER"
clang -O2 -Wall -Wextra -fobjc-arc -DX1E_HV_FRAMEWORK=1 \
  -I"$SRC_DIR/include" -I"$SRC_DIR/../userspace" \
  -c "$SRC_DIR/x1e_hv.c" -o /tmp/x1e_hv_fw.o
clang -O2 -Wall -Wextra -DX1E_HV_FRAMEWORK=1 \
  -I"$SRC_DIR/include" -I"$SRC_DIR/../userspace" \
  -c "$SRC_DIR/x1e_hv_gic.c" -o /tmp/x1e_hv_gic_fw.o
clang -O2 -Wall -Wextra -fobjc-arc -DX1E_HV_FRAMEWORK=1 \
  -I"$SRC_DIR/include" -I"$SRC_DIR/../userspace" \
  -c "$SRC_DIR/x1e_hv_objc.m" -o /tmp/x1e_hv_objc_fw.o

clang -dynamiclib -arch arm64 \
  /tmp/x1e_hv_fw.o /tmp/x1e_hv_gic_fw.o /tmp/x1e_hv_objc_fw.o \
  -framework Foundation -lobjc \
  -install_name /System/Library/Frameworks/Hypervisor.framework/Versions/A/Hypervisor \
  -compatibility_version 1.0.0 -current_version 308.1.7 \
  -o "$VER/Hypervisor"

ln -sfn A "$FW/Versions/Current"
ln -sfn Versions/Current/Hypervisor "$FW/Hypervisor"
codesign -f -s - "$VER/Hypervisor" 2>/dev/null || true
rm -f /tmp/x1e_hv_fw.o /tmp/x1e_hv_gic_fw.o /tmp/x1e_hv_objc_fw.o

if [ -f "$SRC_DIR/x1e_va39_compat.c" ]; then
  clang -O2 -Wall -Wextra -dynamiclib -arch arm64 \
    "$SRC_DIR/x1e_va39_compat.c" \
    -install_name "$OUT_ROOT/libx1e_va39_compat.dylib" \
    -o "$OUT_ROOT/libx1e_va39_compat.dylib"
  codesign -f -s - "$OUT_ROOT/libx1e_va39_compat.dylib" 2>/dev/null || true
  echo "Built $OUT_ROOT/libx1e_va39_compat.dylib"
fi

echo "Built $VER/Hypervisor:"
nm -gU "$VER/Hypervisor" | grep -E "hv_|_hv_" | wc -l
