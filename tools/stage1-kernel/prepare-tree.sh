#!/usr/bin/env bash
# Prepare build/xnu-x1e/xnu and build/xnu-x1e/platform from macOS-DroidVM outputs + this repo's patches.
#   xnu:      $DVM/out/k27/xnu (k27 baseline, verified at commit 2681bf7) + patches/xnu-x1e/series
#   platform: $DVM/out/x12377/un/build/platform-12377-arm64e/{ArmCpu,ArmDTPlatform} + patches/drivers/Arm*.patch
# Re-running refuses to overwrite an existing tree unless FORCE=1.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
DVM="${DVM_DIR:-$HOME/Documents/Github/xnulinux-dvm}"
WORK="$ROOT/build/xnu-x1e"
XNU_SRC="$DVM/out/k27/xnu"
PLAT_SRC="$DVM/out/x12377/un/build/platform-12377-arm64e"

[ -d "$XNU_SRC/osfmk" ] || { echo "missing $XNU_SRC (run macOS-DroidVM setup-env.py x12377 / product.py kernel first)" >&2; exit 1; }
[ -f "$PLAT_SRC/ArmCpu/ArmCpu.cpp" ] || { echo "missing $PLAT_SRC/ArmCpu (build the DroidVM x12377 platform first)" >&2; exit 1; }
if [ -e "$WORK/xnu" ] && [ "${FORCE:-0}" != 1 ]; then echo "$WORK/xnu exists (FORCE=1 to recreate)" >&2; exit 1; fi

base=$(git -C "$XNU_SRC" rev-parse --short HEAD 2>/dev/null || echo unknown)
[ "$base" = 2681bf7 ] || echo "warning: DroidVM k27 tree is at $base, patches were verified on 2681bf7" >&2

rm -rf "$WORK/xnu" "$WORK/platform"
mkdir -p "$WORK/xnu" "$WORK/platform"
git -C "$XNU_SRC" archive HEAD | tar -x -C "$WORK/xnu"
# Keep 0043 (MACH_ASSERT=0 / PROC_REF_DEBUG=0 / IOASSERT=0) enabled by default, matching main.
# Set X1E_ENABLE_0043=0 as an explicit escape hatch; build-xnu-x1e.sh automatically detects
# ABI drift whenever 0043 toggles and purges stale objects.
X1E_ENABLE_0043="${X1E_ENABLE_0043:-1}"
applied_patches=0
while read -r p; do
  [ -n "$p" ] || continue
  if [ "$p" = "0043-x1e-dev-no-assertions.patch" ] && [ "$X1E_ENABLE_0043" != "1" ]; then
    echo "  xnu  -- $p (skipped; set X1E_ENABLE_0043=1 to enable)"
    continue
  fi
  echo "  xnu  <- $p"
  if command -v git >/dev/null 2>&1 && (cd "$WORK/xnu" && GIT_CEILING_DIRECTORIES="$WORK" git apply -p1 --check "$ROOT/patches/xnu-x1e/$p" >/dev/null 2>&1); then
    (cd "$WORK/xnu" && GIT_CEILING_DIRECTORIES="$WORK" git apply -p1 "$ROOT/patches/xnu-x1e/$p")
  else
    patch -s -p1 -d "$WORK/xnu" < "$ROOT/patches/xnu-x1e/$p"
  fi
  applied_patches=$((applied_patches + 1))
done < "$ROOT/patches/xnu-x1e/series"

cp -a "$PLAT_SRC/ArmCpu" "$PLAT_SRC/ArmDTPlatform" "$WORK/platform/"
rm -f "$WORK/platform"/*/*.o "$WORK/platform"/*/*.a
apply_driver_patch() {
  local p="$1"
  echo "  plat <- $(basename "$p")"
  # Prefer strict git apply (works outside a git repo); it is insensitive to
  # GNU patch fuzz/locale quirks. Pin GIT_CEILING_DIRECTORIES="$WORK" so running
  # inside the enclosing repo never walks up to $ROOT/.git and silently skips patches.
  if command -v git >/dev/null 2>&1 && (cd "$WORK/platform" && GIT_CEILING_DIRECTORIES="$WORK" git apply -p1 --check "$p" >/dev/null 2>&1); then
    (cd "$WORK/platform" && GIT_CEILING_DIRECTORIES="$WORK" git apply -p1 "$p")
  else
    patch -s -p1 -F0 -d "$WORK/platform" < "$p"
  fi
}
for p in "$ROOT"/patches/drivers/ArmCpu-*.patch "$ROOT"/patches/drivers/ArmDTPlatform-*.patch; do
  apply_driver_patch "$p"
done
echo "ready: $WORK/xnu ($base + $applied_patches patches, 0043=${X1E_ENABLE_0043}), $WORK/platform"
