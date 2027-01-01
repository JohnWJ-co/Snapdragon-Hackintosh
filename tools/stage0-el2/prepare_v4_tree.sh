#!/usr/bin/env bash
# Reconstruct build/xnu-v4/ cleanly from public repository history + macOS-DroidVM outputs.
# Baseline ("k8k9 without 0038"): commit 6861d821f5576a82b84aaffbd7c259a099627397
# (branch origin/fix/panic-wait-and-user-pac = origin/main 287888c + 1 commit), minus 0038-x1e-s2idle-system-sleep.patch.
#
# Note on patches/xnu-v4/:
#   - 0001-xnu-el2-v4.patch already includes the XNU source changes from 0048..0052.
#   - 0017/0018/0022/0023/0024 are archival copies of patches/xnu-x1e/0048..0052 and are placed under
#     $V4/patches/xnu-x1e/ for reference only (NOT re-applied onto xnu/).
#   - 0020/0021 patch tools/stage1-kc/native-gpu/{X1ESurfaceFence.h,test_scanout_fences.cpp}.
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
V4="${V4_DIR:-$ROOT/build/xnu-v4}"
DVM="${DVM_DIR:-$HOME/Documents/Github/xnulinux-dvm}"
PIN_K8K9="6861d821f5576a82b84aaffbd7c259a099627397"

resolve_k8k9_ref() {
  if [ -n "${K8K9_REF:-}" ]; then
    if git -C "$ROOT" cat-file -e "${K8K9_REF}^{commit}" 2>/dev/null; then
      echo "$K8K9_REF"
      return 0
    fi
    echo "ERROR: K8K9_REF=$K8K9_REF not found in $ROOT" >&2
    return 1
  fi
  for cand in "$PIN_K8K9" "origin/fix/panic-wait-and-user-pac" "fix/panic-wait-and-user-pac"; do
    if git -C "$ROOT" cat-file -e "${cand}^{commit}" 2>/dev/null; then
      echo "$cand"
      return 0
    fi
  done
  echo "ERROR: k8k9 baseline commit ($PIN_K8K9) not found in $ROOT." >&2
  echo "Run: git -C \"$ROOT\" fetch origin fix/panic-wait-and-user-pac" >&2
  return 1
}

K8K9=$(resolve_k8k9_ref)
K8K9_SHA=$(git -C "$ROOT" rev-parse "$K8K9")
echo "Using k8k9 baseline: $K8K9 ($K8K9_SHA)"
if [ "$K8K9_SHA" != "$PIN_K8K9" ]; then
  echo "WARNING: baseline SHA differs from verified k8k9 commit $PIN_K8K9" >&2
fi

[ -d "$DVM/out/k27/xnu/osfmk" ] || {
  echo "ERROR: missing $DVM/out/k27/xnu (set DVM_DIR or run macOS-DroidVM setup first)" >&2
  exit 1
}
[ -f "$DVM/out/x12377/un/build/platform-12377-arm64e/ArmCpu/ArmCpu.cpp" ] || {
  echo "ERROR: missing $DVM/out/x12377/un/build/platform-12377-arm64e/ArmCpu" >&2
  exit 1
}

if [ -e "$V4" ] && [ "${FORCE:-0}" != "1" ]; then
  echo "ERROR: $V4 already exists (pass FORCE=1 to recreate)" >&2
  exit 1
fi

rm -rf "$V4"
mkdir -p "$V4"

echo "==> Exporting baseline sources (patches/xnu-x1e, patches/drivers, tools/stage1-kernel, tools/stage1-kc)..."
git -C "$ROOT" archive "$K8K9_SHA" patches/xnu-x1e patches/drivers tools/stage1-kernel tools/stage1-kc | tar -x -C "$V4"

echo "==> Dropping 0038-x1e-s2idle-system-sleep.patch from series..."
python3 - "$V4/patches/xnu-x1e/series" <<'PY'
import pathlib, sys
p = pathlib.Path(sys.argv[1])
lines = p.read_text().splitlines()
kept = [l for l in lines if l.strip() != "0038-x1e-s2idle-system-sleep.patch"]
assert len(kept) == len(lines) - 1, f"expected to remove exactly one 0038 line (got {len(lines)} -> {len(kept)})"
p.write_text("\n".join(kept) + "\n")
PY

echo "==> Preparing XNU + platform trees via prepare-tree.sh..."
DVM_DIR="$DVM" FORCE=1 bash "$V4/tools/stage1-kernel/prepare-tree.sh"

PDIR="$ROOT/patches/xnu-v4"
apply_patch() {
  local name="$1" target="$2"
  echo "  patch <- $name ($target)"
  patch -s -p1 --fuzz=0 -d "$target" -i "$PDIR/$name"
}

echo "==> Applying all patches from patches/xnu-v4/ (strict --fuzz=0)..."
apply_patch 0001-xnu-el2-v4.patch               "$V4/build/xnu-x1e/xnu"
apply_patch 0002-platform-el2-v4.patch          "$V4/build/xnu-x1e/platform"
apply_patch 0003-nvme-readonly.patch            "$V4/tools/stage1-kc/native-nvme"
apply_patch 0004-gop-minimal.patch              "$V4/tools/stage1-kc/native-display"
apply_patch 0005-extdisp-minimal.patch          "$V4/tools/stage1-kc/native-display"
apply_patch 0006-build-no-ane.patch             "$V4/tools/stage1-kernel"
apply_patch 0007-usb-smmu-safety.patch          "$V4/tools/stage1-kc/native-usb"
apply_patch 0008-usb-smmu-header.patch          "$V4/tools/stage1-kc/native-usb"
apply_patch 0009-gpu-probe-smmu-gr1.patch       "$V4/tools/stage1-kc/native-gpu"
apply_patch 0010-gpu-gmu-cp-gate.patch          "$V4/tools/stage1-kc/native-gpu"
apply_patch 0011-gpu-cp-nozap.patch             "$V4/tools/stage1-kc/native-gpu"
apply_patch 0012-gpu-secure-exit-header.patch   "$V4/tools/stage1-kc/native-gpu"
apply_patch 0013-wifi-probe-outside-addon.patch "$V4/tools/stage1-kc/native-wifi"
apply_patch 0014-aes-ean-ionvram.patch          "$V4/tools/stage1-kc/native-aes"
apply_patch 0015-gpu-secure-exit-test.patch     "$V4/tools/stage1-kc/native-gpu"
apply_patch 0016-usb-smmu-test.patch            "$V4/tools/stage1-kc/native-usb"
# Archival XNU patch files (already folded into 0001-xnu-el2-v4.patch; do NOT re-apply to xnu/)
apply_patch 0017-xnu-patch-0048-nullfs.patch         "$V4/patches/xnu-x1e"
apply_patch 0018-xnu-patch-0049-commpage-pauth.patch "$V4/patches/xnu-x1e"
apply_patch 0019-gpu-service-manifest-wait.patch     "$V4/tools/stage1-kc/native-gpu"
apply_patch 0020-gpu-surface-fence-wait.patch        "$V4/tools/stage1-kc/native-gpu"
apply_patch 0021-gpu-scanout-fences-test.patch       "$V4/tools/stage1-kc/native-gpu"
apply_patch 0049-gpu-client-lock.patch               "$V4"   # after 0019, same file
apply_patch 0050-gpu-release-later.patch             "$V4"   # after 0049
apply_patch 0022-xnu-patch-0050-fast-timebase.patch  "$V4/patches/xnu-x1e"
apply_patch 0023-xnu-patch-0051-batched-refmod.patch "$V4/patches/xnu-x1e"
apply_patch 0024-xnu-patch-0052-mmap-align.patch     "$V4/patches/xnu-x1e"
# Later changes to the same tree, one file each. save-v4-patches.sh would fold them into 0001; drop them here if you run it.
apply_patch 0025-hv-slots-limits-env.patch      "$V4/build/xnu-x1e/xnu"
apply_patch 0026-hv-demand-memory.patch         "$V4/build/xnu-x1e/xnu"
apply_patch 0027-hv-table-pool.patch            "$V4/build/xnu-x1e/xnu"
apply_patch 0028-vm-macos-compressor.patch      "$V4/build/xnu-x1e/xnu"
apply_patch 0029-hv-tables-on-demand.patch      "$V4/build/xnu-x1e/xnu"   # needs patches/efi/el2-m1/0008
apply_patch 0030-work-interval-instances.patch  "$V4/build/xnu-x1e/xnu"
apply_patch 0060-user-va-no-gpu-carveout.patch  "$V4/build/xnu-x1e/xnu"
# Drivers for build_v5_clean.py --usbc: USB-C, external displays, battery, USB4 and sound. Off by default: a build without --usbc stays as it was.
if [ "${USBC:-0}" = "1" ]; then
  apply_patch 0031-el2-full-display-driver.patch      "$V4"
  apply_patch 0032-usb3-typec-route.patch             "$V4"
  apply_patch 0033-usb4-port-handback.patch           "$V4"
  apply_patch 0034-usb4-tb3-device.patch              "$V4"
  apply_patch 0035-usb4-rx-idle.patch                 "$V4"
  apply_patch 0036-adsp-from-before-el2.patch         "$V4"
  apply_patch 0037-typec-ucsi-dp-auto.patch           "$V4"
fi
# Drivers for build_v5_clean.py --usbc: USB-C, external displays, battery, USB4, sound, video, light sensor and camera. USBC=1 leaves the tree without --usbc as it was.
if [ "${USBC:-0}" = "1" ]; then
  apply_patch 0038-audio-smmu-groups.patch            "$V4"
  apply_patch 0039-full-adsp-ready.patch              "$V4"
  apply_patch 0040-audio-quad-routing.patch           "$V4"
  apply_patch 0041-audio-prime-dsp.patch              "$V4"
  apply_patch 0042-audio-fault-recovery.patch         "$V4"
  apply_patch 0043-audio-supply.patch                 "$V4"
  apply_patch 0044-typec-early-port-reset.patch       "$V4"
  apply_patch 0045-usb4-link-recovery.patch           "$V4"
  apply_patch 0046-video-many-sessions-idle-off.patch "$V4"
  apply_patch 0047-video-firmware-without-gunyah.patch "$V4"
  apply_patch 0051-video-av1-hidden-pictures.patch    "$V4"
  apply_patch 0052-light-sensor-listener.patch        "$V4"
  apply_patch 0053-streams-all-groups.patch           "$V4"
  apply_patch 0054-camera-heap-buffers.patch          "$V4"
  apply_patch 0061-airdrop-wifi-bt.patch              "$V4"   # PR 120; 0056 and 0059 change the same files
  apply_patch 0062-airdrop-resident-channel.patch     "$V4"
  apply_patch 0063-airdrop-link-and-ble-duplicates.patch "$V4"
  apply_patch 0064-airdrop-search-before-scans.patch  "$V4"
  apply_patch 0048-sandbox-grant-video-decoder.patch  "$V4/build/xnu-x1e/xnu"
  apply_patch 0055-s2idle.patch                       "$V4/build/xnu-x1e/xnu"
  apply_patch 0058-s2idle-retention.patch             "$V4/build/xnu-x1e/xnu"
  apply_patch 0056-sleep-drivers.patch                "$V4"
  apply_patch 0059-sleep-part-power.patch             "$V4"
  apply_patch 0057-usb-power-tree.patch               "$V4/build/xnu-x1e/platform"
  apply_patch 0065-npu-from-before-el2.patch          "$V4"   # only built with --npu
  apply_patch 0066-ane-chip-id-from-the-driver.patch  "$V4/build/xnu-x1e/xnu"
fi

echo "OK: reconstructed $V4 cleanly (k8k9 $K8K9_SHA minus 0038 + patches/xnu-v4/)"
