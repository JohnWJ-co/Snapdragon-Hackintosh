#!/bin/bash
# Exports build/xnu-v4 diffs (relative to k8k9-without-0038 baseline commits) into patches/xnu-v4/
# and proves they cleanly reconstruct both modified trees.
set -euo pipefail
R=$(cd "$(dirname "$0")/../.." && pwd)
V4="$R/build/xnu-v4"
X="$V4/build/xnu-x1e/xnu"
P="$V4/build/xnu-x1e/platform"
OUT="$R/patches/xnu-v4"
mkdir -p "$OUT"

git -C "$X" add -A -N .
git -C "$X" diff --no-ext-diff --src-prefix=a/ --dst-prefix=b/ -- . ':!*.o' ':!*.a' ':!*.orig' > "$OUT/0001-xnu-el2-v4.patch"
git -C "$P" add -A -N .
git -C "$P" diff --no-ext-diff --src-prefix=a/ --dst-prefix=b/ -- . ':!*.o' ':!*.a' ':!*.orig' > "$OUT/0002-platform-el2-v4.patch"

# Snapshot tool/driver diffs against read-only k8k9 source
K8K9_ROOT="${K8K9_ROOT:-$R/../Snapdragon-Hackintosh/build/rollout/k8k9}"
K8K9_NVME="$K8K9_ROOT/tools/stage1-kc/native-nvme/X1ENVMeBlock.cpp"
if [ -f "$K8K9_NVME" ]; then
  diff -u --label a/X1ENVMeBlock.cpp --label b/X1ENVMeBlock.cpp "$K8K9_NVME" "$V4/tools/stage1-kc/native-nvme/X1ENVMeBlock.cpp" > "$OUT/0003-nvme-readonly.patch" || [ $? = 1 ]
fi
if [ -f "$K8K9_ROOT/tools/stage1-kc/native-display/X1EGopDisplay.cpp" ]; then
  diff -u --label a/X1EGopDisplay.cpp --label b/X1EGopDisplay.cpp "$K8K9_ROOT/tools/stage1-kc/native-display/X1EGopDisplay.cpp" "$V4/tools/stage1-kc/native-display/X1EGopDisplay.cpp" > "$OUT/0004-gop-minimal.patch" || [ $? = 1 ]
fi
if [ -f "$K8K9_ROOT/tools/stage1-kc/native-display/X1EExternalDisplay.h" ]; then
  diff -u --label a/X1EExternalDisplay.h --label b/X1EExternalDisplay.h "$K8K9_ROOT/tools/stage1-kc/native-display/X1EExternalDisplay.h" "$V4/tools/stage1-kc/native-display/X1EExternalDisplay.h" > "$OUT/0005-extdisp-minimal.patch" || [ $? = 1 ]
fi
if [ -f "$K8K9_ROOT/tools/stage1-kernel/build-xnu-x1e.sh" ]; then
  diff -u --label a/build-xnu-x1e.sh --label b/build-xnu-x1e.sh "$K8K9_ROOT/tools/stage1-kernel/build-xnu-x1e.sh" "$V4/tools/stage1-kernel/build-xnu-x1e.sh" > "$OUT/0006-build-no-ane.patch" || [ $? = 1 ]
fi
if [ -f "$K8K9_ROOT/tools/stage1-kc/native-usb/X1EUsbXhci.cpp" ]; then
  diff -u --label a/X1EUsbXhci.cpp --label b/X1EUsbXhci.cpp "$K8K9_ROOT/tools/stage1-kc/native-usb/X1EUsbXhci.cpp" "$V4/tools/stage1-kc/native-usb/X1EUsbXhci.cpp" > "$OUT/0007-usb-smmu-safety.patch" || [ $? = 1 ]
fi
if [ -f "$V4/tools/stage1-kc/native-usb/X1EUsbSmmu.hpp" ]; then
  diff -uN --label a/X1EUsbSmmu.hpp --label b/X1EUsbSmmu.hpp /dev/null "$V4/tools/stage1-kc/native-usb/X1EUsbSmmu.hpp" > "$OUT/0008-usb-smmu-header.patch" || [ $? = 1 ]
fi
if [ -f "$K8K9_ROOT/tools/stage1-kc/native-gpu/X1EAdrenoProbe.cpp" ]; then
  diff -u --label a/X1EAdrenoProbe.cpp --label b/X1EAdrenoProbe.cpp "$K8K9_ROOT/tools/stage1-kc/native-gpu/X1EAdrenoProbe.cpp" "$V4/tools/stage1-kc/native-gpu/X1EAdrenoProbe.cpp" > "$OUT/0009-gpu-probe-smmu-gr1.patch" || [ $? = 1 ]
fi
if [ -f "$K8K9_ROOT/tools/stage1-kc/native-gpu/X1EAdrenoGmu.cpp" ]; then
  diff -u --label a/X1EAdrenoGmu.cpp --label b/X1EAdrenoGmu.cpp "$K8K9_ROOT/tools/stage1-kc/native-gpu/X1EAdrenoGmu.cpp" "$V4/tools/stage1-kc/native-gpu/X1EAdrenoGmu.cpp" > "$OUT/0010-gpu-gmu-cp-gate.patch" || [ $? = 1 ]
fi
if [ -f "$K8K9_ROOT/tools/stage1-kc/native-gpu/X1EAdrenoCp.cpp" ]; then
  diff -u --label a/X1EAdrenoCp.cpp --label b/X1EAdrenoCp.cpp "$K8K9_ROOT/tools/stage1-kc/native-gpu/X1EAdrenoCp.cpp" "$V4/tools/stage1-kc/native-gpu/X1EAdrenoCp.cpp" > "$OUT/0011-gpu-cp-nozap.patch" || [ $? = 1 ]
fi
if [ -f "$V4/tools/stage1-kc/native-gpu/X1EAdrenoSecureExit.hpp" ]; then
  diff -uN --label a/X1EAdrenoSecureExit.hpp --label b/X1EAdrenoSecureExit.hpp /dev/null "$V4/tools/stage1-kc/native-gpu/X1EAdrenoSecureExit.hpp" > "$OUT/0012-gpu-secure-exit-header.patch" || [ $? = 1 ]
fi
if [ -f "$K8K9_ROOT/tools/stage1-kc/native-wifi/X1EWifiProbe.cpp" ]; then
  diff -u --label a/X1EWifiProbe.cpp --label b/X1EWifiProbe.cpp "$K8K9_ROOT/tools/stage1-kc/native-wifi/X1EWifiProbe.cpp" "$V4/tools/stage1-kc/native-wifi/X1EWifiProbe.cpp" > "$OUT/0013-wifi-probe-outside-addon.patch" || [ $? = 1 ]
fi
if [ -f "$K8K9_ROOT/tools/stage1-kc/native-aes/X1EEAN.cpp" ]; then
  diff -u --label a/X1EEAN.cpp --label b/X1EEAN.cpp "$K8K9_ROOT/tools/stage1-kc/native-aes/X1EEAN.cpp" "$V4/tools/stage1-kc/native-aes/X1EEAN.cpp" > "$OUT/0014-aes-ean-ionvram.patch" || [ $? = 1 ]
fi
if [ -f "$V4/tools/stage1-kc/native-gpu/test_adreno_secure_exit.cpp" ]; then
  diff -uN --label a/test_adreno_secure_exit.cpp --label b/test_adreno_secure_exit.cpp /dev/null "$V4/tools/stage1-kc/native-gpu/test_adreno_secure_exit.cpp" > "$OUT/0015-gpu-secure-exit-test.patch" || [ $? = 1 ]
fi
if [ -f "$V4/tools/stage1-kc/native-usb/test_usb_smmu.cpp" ]; then
  diff -uN --label a/test_usb_smmu.cpp --label b/test_usb_smmu.cpp /dev/null "$V4/tools/stage1-kc/native-usb/test_usb_smmu.cpp" > "$OUT/0016-usb-smmu-test.patch" || [ $? = 1 ]
fi
if [ -f "$V4/patches/xnu-x1e/0048-x1e-enable-nullfs.patch" ]; then
  diff -uN --label a/0048-x1e-enable-nullfs.patch --label b/0048-x1e-enable-nullfs.patch /dev/null "$V4/patches/xnu-x1e/0048-x1e-enable-nullfs.patch" > "$OUT/0017-xnu-patch-0048-nullfs.patch" || [ $? = 1 ]
fi
if [ -f "$V4/patches/xnu-x1e/0049-x1e-commpage-pauth-from-isar1.patch" ]; then
  diff -uN --label a/0049-x1e-commpage-pauth-from-isar1.patch --label b/0049-x1e-commpage-pauth-from-isar1.patch /dev/null "$V4/patches/xnu-x1e/0049-x1e-commpage-pauth-from-isar1.patch" > "$OUT/0018-xnu-patch-0049-commpage-pauth.patch" || [ $? = 1 ]
fi
if [ -f "$K8K9_ROOT/tools/stage1-kc/native-gpu/X1EAdrenoService.cpp" ]; then
  diff -u --label a/X1EAdrenoService.cpp --label b/X1EAdrenoService.cpp "$K8K9_ROOT/tools/stage1-kc/native-gpu/X1EAdrenoService.cpp" "$V4/tools/stage1-kc/native-gpu/X1EAdrenoService.cpp" > "$OUT/0019-gpu-service-manifest-wait.patch" || [ $? = 1 ]
fi
if [ -f "$K8K9_ROOT/tools/stage1-kc/native-gpu/X1ESurfaceFence.h" ]; then
  diff -u --label a/X1ESurfaceFence.h --label b/X1ESurfaceFence.h "$K8K9_ROOT/tools/stage1-kc/native-gpu/X1ESurfaceFence.h" "$V4/tools/stage1-kc/native-gpu/X1ESurfaceFence.h" > "$OUT/0020-gpu-surface-fence-wait.patch" || [ $? = 1 ]
fi
if [ -f "$K8K9_ROOT/tools/stage1-kc/native-gpu/test_scanout_fences.cpp" ]; then
  diff -u --label a/test_scanout_fences.cpp --label b/test_scanout_fences.cpp "$K8K9_ROOT/tools/stage1-kc/native-gpu/test_scanout_fences.cpp" "$V4/tools/stage1-kc/native-gpu/test_scanout_fences.cpp" > "$OUT/0021-gpu-scanout-fences-test.patch" || [ $? = 1 ]
fi
if [ -f "$V4/patches/xnu-x1e/0050-x1e-fast-timebase-traps.patch" ]; then
  diff -uN --label a/0050-x1e-fast-timebase-traps.patch --label b/0050-x1e-fast-timebase-traps.patch /dev/null "$V4/patches/xnu-x1e/0050-x1e-fast-timebase-traps.patch" > "$OUT/0022-xnu-patch-0050-fast-timebase.patch" || [ $? = 1 ]
fi
if [ -f "$V4/patches/xnu-x1e/0051-x1e-batched-refmod-clear.patch" ]; then
  diff -uN --label a/0051-x1e-batched-refmod-clear.patch --label b/0051-x1e-batched-refmod-clear.patch /dev/null "$V4/patches/xnu-x1e/0051-x1e-batched-refmod-clear.patch" > "$OUT/0023-xnu-patch-0051-batched-refmod.patch" || [ $? = 1 ]
fi
if [ -f "$V4/patches/xnu-x1e/0052-x1e-large-anon-mmap-natural-align.patch" ]; then
  diff -uN --label a/0052-x1e-large-anon-mmap-natural-align.patch --label b/0052-x1e-large-anon-mmap-natural-align.patch /dev/null "$V4/patches/xnu-x1e/0052-x1e-large-anon-mmap-natural-align.patch" > "$OUT/0024-xnu-patch-0052-mmap-align.patch" || [ $? = 1 ]
fi

# Verify patch round-trip into temp dirs from baseline HEAD
t=$(mktemp -d); trap 'rm -rf "$t"' EXIT
mkdir -p "$t/x" "$t/p"
git -C "$X" archive HEAD | tar x -C "$t/x"
git -C "$P" archive HEAD | tar x -C "$t/p"
patch -s -p1 -d "$t/x" < "$OUT/0001-xnu-el2-v4.patch"
patch -s -p1 -d "$t/p" < "$OUT/0002-platform-el2-v4.patch"
diff -rq --exclude=.git --exclude='*.orig' --exclude='*.o' --exclude='*.a' "$t/x" "$X"
diff -rq --exclude=.git --exclude='*.orig' --exclude='*.o' --exclude='*.a' "$t/p" "$P"
verify_file() {
  local patchfile="$1" src="$2" dst="$3" name="$4"
  if [ -f "$OUT/$patchfile" ]; then
    cp "$src" "$t/$name"
    patch -s -p1 -d "$t" < "$OUT/$patchfile"
    diff -q "$t/$name" "$dst"
  fi
}
verify_file 0003-nvme-readonly.patch "$K8K9_NVME" "$V4/tools/stage1-kc/native-nvme/X1ENVMeBlock.cpp" X1ENVMeBlock.cpp
verify_file 0004-gop-minimal.patch "$K8K9_ROOT/tools/stage1-kc/native-display/X1EGopDisplay.cpp" "$V4/tools/stage1-kc/native-display/X1EGopDisplay.cpp" X1EGopDisplay.cpp
verify_file 0005-extdisp-minimal.patch "$K8K9_ROOT/tools/stage1-kc/native-display/X1EExternalDisplay.h" "$V4/tools/stage1-kc/native-display/X1EExternalDisplay.h" X1EExternalDisplay.h
verify_file 0006-build-no-ane.patch "$K8K9_ROOT/tools/stage1-kernel/build-xnu-x1e.sh" "$V4/tools/stage1-kernel/build-xnu-x1e.sh" build-xnu-x1e.sh
verify_file 0007-usb-smmu-safety.patch "$K8K9_ROOT/tools/stage1-kc/native-usb/X1EUsbXhci.cpp" "$V4/tools/stage1-kc/native-usb/X1EUsbXhci.cpp" X1EUsbXhci.cpp
if [ -f "$OUT/0008-usb-smmu-header.patch" ]; then
  : > "$t/X1EUsbSmmu.hpp"
  patch -s -p1 -d "$t" < "$OUT/0008-usb-smmu-header.patch"
  diff -q "$t/X1EUsbSmmu.hpp" "$V4/tools/stage1-kc/native-usb/X1EUsbSmmu.hpp"
fi
verify_file 0009-gpu-probe-smmu-gr1.patch "$K8K9_ROOT/tools/stage1-kc/native-gpu/X1EAdrenoProbe.cpp" "$V4/tools/stage1-kc/native-gpu/X1EAdrenoProbe.cpp" X1EAdrenoProbe.cpp
verify_file 0010-gpu-gmu-cp-gate.patch "$K8K9_ROOT/tools/stage1-kc/native-gpu/X1EAdrenoGmu.cpp" "$V4/tools/stage1-kc/native-gpu/X1EAdrenoGmu.cpp" X1EAdrenoGmu.cpp
verify_file 0011-gpu-cp-nozap.patch "$K8K9_ROOT/tools/stage1-kc/native-gpu/X1EAdrenoCp.cpp" "$V4/tools/stage1-kc/native-gpu/X1EAdrenoCp.cpp" X1EAdrenoCp.cpp
if [ -f "$OUT/0012-gpu-secure-exit-header.patch" ]; then
  : > "$t/X1EAdrenoSecureExit.hpp"
  patch -s -p1 -d "$t" < "$OUT/0012-gpu-secure-exit-header.patch"
  diff -q "$t/X1EAdrenoSecureExit.hpp" "$V4/tools/stage1-kc/native-gpu/X1EAdrenoSecureExit.hpp"
fi
verify_file 0013-wifi-probe-outside-addon.patch "$K8K9_ROOT/tools/stage1-kc/native-wifi/X1EWifiProbe.cpp" "$V4/tools/stage1-kc/native-wifi/X1EWifiProbe.cpp" X1EWifiProbe.cpp
verify_file 0014-aes-ean-ionvram.patch "$K8K9_ROOT/tools/stage1-kc/native-aes/X1EEAN.cpp" "$V4/tools/stage1-kc/native-aes/X1EEAN.cpp" X1EEAN.cpp
verify_new_file() {
  local patchfile="$1" dst="$2" name="$3"
  if [ -f "$OUT/$patchfile" ]; then
    : > "$t/$name"
    patch -s -p1 -d "$t" < "$OUT/$patchfile"
    diff -q "$t/$name" "$dst"
  fi
}
verify_new_file 0015-gpu-secure-exit-test.patch "$V4/tools/stage1-kc/native-gpu/test_adreno_secure_exit.cpp" test_adreno_secure_exit.cpp
verify_new_file 0016-usb-smmu-test.patch "$V4/tools/stage1-kc/native-usb/test_usb_smmu.cpp" test_usb_smmu.cpp
verify_new_file 0017-xnu-patch-0048-nullfs.patch "$V4/patches/xnu-x1e/0048-x1e-enable-nullfs.patch" 0048-x1e-enable-nullfs.patch
verify_new_file 0018-xnu-patch-0049-commpage-pauth.patch "$V4/patches/xnu-x1e/0049-x1e-commpage-pauth-from-isar1.patch" 0049-x1e-commpage-pauth-from-isar1.patch
verify_file 0019-gpu-service-manifest-wait.patch "$K8K9_ROOT/tools/stage1-kc/native-gpu/X1EAdrenoService.cpp" "$V4/tools/stage1-kc/native-gpu/X1EAdrenoService.cpp" X1EAdrenoService.cpp
verify_file 0020-gpu-surface-fence-wait.patch "$K8K9_ROOT/tools/stage1-kc/native-gpu/X1ESurfaceFence.h" "$V4/tools/stage1-kc/native-gpu/X1ESurfaceFence.h" X1ESurfaceFence.h
verify_file 0021-gpu-scanout-fences-test.patch "$K8K9_ROOT/tools/stage1-kc/native-gpu/test_scanout_fences.cpp" "$V4/tools/stage1-kc/native-gpu/test_scanout_fences.cpp" test_scanout_fences.cpp
verify_new_file 0022-xnu-patch-0050-fast-timebase.patch "$V4/patches/xnu-x1e/0050-x1e-fast-timebase-traps.patch" 0050-x1e-fast-timebase-traps.patch
verify_new_file 0023-xnu-patch-0051-batched-refmod.patch "$V4/patches/xnu-x1e/0051-x1e-batched-refmod-clear.patch" 0051-x1e-batched-refmod-clear.patch
verify_new_file 0024-xnu-patch-0052-mmap-align.patch "$V4/patches/xnu-x1e/0052-x1e-large-anon-mmap-natural-align.patch" 0052-x1e-large-anon-mmap-natural-align.patch
wc -l "$OUT"/*.patch
echo "v4 patches rebuild all trees cleanly"
