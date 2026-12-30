#!/bin/bash
# Build the clean-room Hypervisor.framework from tools/stage0-el2/hvlib/. Runs on any Mac with the
# Xcode command line tools, not only on the target; the result is arm64.
#
# Usage: bash build-framework-macos.sh [output folder, default /usr/local/lib/x1ehv]
#
# On the target the folder has to be /usr/local/lib/x1ehv: the kernel gives that path to every program
# that carries com.apple.security.hypervisor (patches/xnu-v4/0025). See section 5.6 of
# docs/el2-v5/reproducing-from-scratch.md for the installation.
set -euo pipefail
SRC_DIR="$(cd "$(dirname "$0")" && pwd)"
INSTALLED=/usr/local/lib/x1ehv
OUT_ROOT="${1:-$INSTALLED}"
FW="$OUT_ROOT/Hypervisor.framework"
VER="$FW/Versions/A"
OBJ="$(mktemp -d)"
trap 'rm -rf "$OBJ"' EXIT

CC=(clang -arch arm64 -mmacosx-version-min=15.2 -O2 -Wall -Wextra)
LIB=(-DX1E_HV_FRAMEWORK=1 -I"$SRC_DIR/include")

mkdir -p "$VER"
"${CC[@]}" "${LIB[@]}" -fobjc-arc -c "$SRC_DIR/x1e_hv.c" -o "$OBJ/hv.o"
"${CC[@]}" "${LIB[@]}" -c "$SRC_DIR/x1e_hv_gic.c" -o "$OBJ/gic.o"
"${CC[@]}" "${LIB[@]}" -fobjc-arc -c "$SRC_DIR/x1e_hv_objc.m" -o "$OBJ/objc.o"
"${CC[@]}" -dynamiclib "$OBJ/hv.o" "$OBJ/gic.o" "$OBJ/objc.o" \
  -framework Foundation -lobjc \
  -install_name /System/Library/Frameworks/Hypervisor.framework/Versions/A/Hypervisor \
  -compatibility_version 1.0.0 -current_version 308.1.7 \
  -o "$VER/Hypervisor"
ln -sfn A "$FW/Versions/Current"
ln -sfn Versions/Current/Hypervisor "$FW/Hypervisor"
codesign -f -s - "$VER/Hypervisor"

"${CC[@]}" -dynamiclib "$SRC_DIR/x1e_va39_compat.c" \
  -install_name "$INSTALLED/libx1e_va39_compat.dylib" \
  -o "$OUT_ROOT/libx1e_va39_compat.dylib"
codesign -f -s - "$OUT_ROOT/libx1e_va39_compat.dylib"

echo "Built $VER/Hypervisor, $(nm -gU "$VER/Hypervisor" | grep -c ' _hv_') hv_ functions"
echo "Built $OUT_ROOT/libx1e_va39_compat.dylib"
