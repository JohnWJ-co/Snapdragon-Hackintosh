#!/usr/bin/env bash
# 在本仓库 build/xnu-x1e/ 下独立构建 X1E80100 裸机 XNU k27 内核（arm64e, MH_EXECUTE）
# 只读使用 ~/Documents/Github/xnulinux-dvm 的工具链、fakeroot、kdk 与 iig 预生成文件，绝不修改该仓库。
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
DVM="${DVM_DIR:-$HOME/Documents/Github/xnulinux-dvm}"
X="$DVM/out/x12377"
TC="$DVM/toolchains/linux"
FR="$X/fakeroot"
FH="$FR/usr/local/lib/kernel-arm64e"

source "$ROOT/tools/stage1-kernel/x1e-profile.sh"
T="$X1E_SOURCE/xnu"
OBJ="$WORK/obj"
SYM="$WORK/sym"
DST="$WORK/dst"
PLAT="$X1E_SOURCE/platform"
KCONF="${KERNEL_CONFIG:-DEVELOPMENT}"
KCONF_LC="${KCONF,,}"
if [[ "$DARWIN_VERSION" == 27.3.0 ]]; then
  export KERNEL_BUILD_OBJROOT="xnu-12377.121.6-X1E-compat-26C60/${KCONF}_ARM64_BCM2837"
fi
JOBS="${JOBS:-$(nproc 2>/dev/null || echo 12)}"

if grep -q '^xnu ' /proc/modules 2>/dev/null; then
  echo "ERROR: hosted xnu.ko is currently running; refusing heavy kernel build." >&2
  exit 1
fi

[ -d "$T/osfmk" ] || { echo "ERROR: clean XNU tree missing at $T" >&2; exit 1; }
[ -d "$PLAT/ArmCpu" ] && [ -d "$PLAT/ArmDTPlatform" ] || { echo "ERROR: platform driver sources missing at $PLAT" >&2; exit 1; }

mkdir -p "$OBJ/${KCONF}_ARM64_BCM2837" "$SYM" "$DST" "$OUT_EFI" "$WORK/tmp" "$WORK/cache"

export TMPDIR="$WORK/tmp"
export XDG_CACHE_HOME="$WORK/cache"
export PATH="$DVM/compat/droidvm-linux/shims:$TC/bin26:$TC/host-deps/usr/bin:/usr/bin:$PATH"
export PYTHONPATH="$DVM/compat/droidvm-linux/pyhook:$TC/python-deps"
export KERNEL_SDKROOT="$FR"
export GUNYAH_LINUX=1
export GUNYAH_LINUX_MAKEFILE="$X/gunyah-linux.mk"
export GUNYAH_LINUX_CC="$TC/bin26/target-clang"
export GUNYAH_LINUX_CXX="$TC/bin26/target-clang++"
export GUNYAH_LINUX_C_SUPPORT=0
export GUNYAH_APPLE_TARGET="arm64e-apple-ios26.0"
export CCC_OVERRIDE_OPTIONS="+-Wno-error=missing-designated-field-initializers +-Wno-unused-but-set-global"

# 拷贝预生成的 iig 输出，避免依赖 Xcode iig
( cd "$DVM/k27/iig" && find DEVELOPMENT_ARM64_BCM2837 -type f ) | while read -r f; do
  dst_f="${f/DEVELOPMENT_ARM64_BCM2837/${KCONF}_ARM64_BCM2837}"
  dst_f="${dst_f/\/DEVELOPMENT\//\/${KCONF}\/}"
  if [ ! -e "$OBJ/$dst_f" ]; then
    mkdir -p "$OBJ/$(dirname "$dst_f")"
    cp "$DVM/k27/iig/$f" "$OBJ/$dst_f"
  fi
  touch -c "$OBJ/$dst_f"
done

OBJDIR="$OBJ/${KCONF}_ARM64_BCM2837"

# Guard against mixed-ABI incremental builds whenever 0043 (MACH_ASSERT / PROC_REF_DEBUG / IOASSERT)
# toggles: those options change binary layouts of struct ipc_port (160B vs 144B), struct thread,
# struct uthread, struct pmap, struct task, and mach_trap_t. Purge $OBJDIR + built platform/native-kext
# objects automatically on any mismatch so stale .o files can never mix with newly compiled ones.
# BEGIN_ABI_DRIFT_GUARD
if [ "$KCONF" = "DEVELOPMENT" ] && [ -d "$OBJDIR" ]; then
  want_mach_assert=0
  want_proc_ref_debug=0
  want_ioassert=0
  if grep -Eq '^#[[:space:]]*KERNEL_DEV[[:space:]]*=.*[[:space:]]mach_assert([[:space:]]|$)' "$T/config/MASTER.arm64.bcm2837"; then
    want_mach_assert=1
  fi
  if grep -Eq '^#[[:space:]]*KERNEL_DEV[[:space:]]*=.*[[:space:]]proc_ref_debug([[:space:]]|$)' "$T/config/MASTER.arm64.bcm2837"; then
    want_proc_ref_debug=1
  fi
  if grep -Eq '^CFLAGS_DEVELOPMENT[[:space:]]*\+=[[:space:]]*-DIOASSERT=1([[:space:]]|$)' "$T/iokit/conf/Makefile.template"; then
    want_ioassert=1
  fi

  abi_drift=""
  if [ -e "$OBJDIR/osfmk/${KCONF}/mach_assert.h" ] && ! grep -q "#define MACH_ASSERT ${want_mach_assert}$" "$OBJDIR/osfmk/${KCONF}/mach_assert.h" 2>/dev/null; then
    abi_drift+=" mach_assert(want=${want_mach_assert})"
  fi
  if [ -e "$OBJDIR/bsd/${KCONF}/proc_ref_debug.h" ] && ! grep -q "#define PROC_REF_DEBUG ${want_proc_ref_debug}$" "$OBJDIR/bsd/${KCONF}/proc_ref_debug.h" 2>/dev/null; then
    abi_drift+=" proc_ref_debug(want=${want_proc_ref_debug})"
  fi
  if [ -e "$OBJDIR/iokit/${KCONF}/Makefile" ] && ! grep -Eq "^CFLAGS_DEVELOPMENT[[:space:]]*\+=[[:space:]]*-DIOASSERT=${want_ioassert}([[:space:]]|$)" "$OBJDIR/iokit/${KCONF}/Makefile" 2>/dev/null; then
    abi_drift+=" ioassert(want=${want_ioassert})"
  fi
  if [ -e "$OBJDIR/iokit/${KCONF}/IOPlatformExpert.cpo.json" ]; then
    # Check both IOPlatformExpert and the actual IOASSERT flag in the iokit build config/command
    if [ "$want_ioassert" = "0" ] && ! grep -q -- "-DIOASSERT=0" "$OBJDIR/iokit/${KCONF}/IOPlatformExpert.cpo.json" 2>/dev/null && ! grep -q -- "-DIOASSERT=0" "$WORK/build-${KCONF_LC}.log" 2>/dev/null; then
      abi_drift+=" iokit_recipe(want_ioassert=0)"
    elif [ "$want_ioassert" = "1" ] && grep -q -- "-DIOASSERT=0" "$OBJDIR/iokit/${KCONF}/IOPlatformExpert.cpo.json" 2>/dev/null; then
      abi_drift+=" iokit_recipe(want_ioassert=1)"
    fi
  fi
  if [ -n "$abi_drift" ]; then
    echo "==> Detected XNU ABI option drift (${abi_drift# }); purging $OBJDIR and native kext objs for clean rebuild..."
    rm -rf "$OBJDIR" "$WORK/native-kexts" "$WORK/native-kexts-${KCONF_LC}"
    if [ "$WORK/platform" != "$PLAT" ]; then
      rm -rf "$WORK/platform"
    else
      rm -f "$WORK/platform"/*/*.o "$WORK/platform"/*/*.a
    fi
    mkdir -p "$OBJDIR"
    ( cd "$DVM/k27/iig" && find DEVELOPMENT_ARM64_BCM2837 -type f ) | while read -r f; do
      dst_f="${f/DEVELOPMENT_ARM64_BCM2837/${KCONF}_ARM64_BCM2837}"
      dst_f="${dst_f/\/DEVELOPMENT\//\/${KCONF}\/}"
      mkdir -p "$OBJ/$(dirname "$dst_f")"
      cp "$DVM/k27/iig/$f" "$OBJ/$dst_f"
      touch -c "$OBJ/$dst_f"
    done
  fi
fi
# END_ABI_DRIFT_GUARD

for o in osfmk/${KCONF}/start.o osfmk/${KCONF}/machine_routines.o pexpert/${KCONF}/pe_init.o osfmk/${KCONF}/startup.o \
  osfmk/${KCONF}/copyio.o osfmk/${KCONF}/pcb.o osfmk/${KCONF}/platform_tests.o iokit/${KCONF}/KernelConfigTables.cpo \
  osfmk/${KCONF}/prng_random.o pexpert/${KCONF}/pe_serial.o osfmk/${KCONF}/rtclock.o osfmk/${KCONF}/arm_init.o \
  osfmk/${KCONF}/video_console.o osfmk/${KCONF}/serial_console.o \
  osfmk/${KCONF}/link_compat.o bsd/${KCONF}/vfs_conf.o bsd/${KCONF}/mockfs_vfsops.o \
  mach.${KCONF_LC}.bcm2837.unstripped.noctf mach.${KCONF_LC}.bcm2837.unstripped mach.${KCONF_LC}.bcm2837 \
  mach.${KCONF_LC}.bcm2837.link/mach.${KCONF_LC}.bcm2837.linkarguments; do
  rm -f "$OBJDIR/$o"
done

# 若 MASTER 配置更新（如启用 mockfs / CONFIG_VOLFS），仅删生成的 Makefile 以触发 doconf 更新而不丢失其余 .o
if [ -e "$OBJDIR/bsd/${KCONF}/mockfs.h" ] && ! grep -q "define MOCKFS 1" "$OBJDIR/bsd/${KCONF}/mockfs.h" 2>/dev/null; then
  rm -f "$OBJDIR/bsd/${KCONF}/Makefile" "$OBJDIR/bsd/${KCONF}/bsd.filelist" "$OBJDIR/mach.${KCONF_LC}.bcm2837.link/mach.${KCONF_LC}.bcm2837.a"
fi
if [ -e "$OBJDIR/bsd/${KCONF}/Makefile" ] && ! grep -q -- "-DCONFIG_VOLFS" "$OBJDIR/bsd/${KCONF}/Makefile" 2>/dev/null; then
  rm -f "$OBJDIR/bsd/${KCONF}/Makefile" "$OBJDIR/bsd/${KCONF}/bsd.filelist" "$OBJDIR/bsd/${KCONF}/vfs_lookup.o" "$OBJDIR/mach.${KCONF_LC}.bcm2837.link/mach.${KCONF_LC}.bcm2837.a"
fi

ARM64E_FLAGS="-D__PTRAUTH_INTRINSICS__=1 -fptrauth-function-pointer-type-discrimination"
X_CFLAGS="$ARM64E_FLAGS -DXNU_SOURCE_CORECRYPTO14=0 -DXNU_SOURCE_PTHREAD=0 -DXNU_NATIVE_PAN=1 -DXNU_ARM_DT_PLATFORM=1 -DXNU_ARMCPU=1 -DXNU_NATIVE_CS_HASH_CACHE=1 -Wno-reserved-identifier -Wno-pre-c11-compat -Wno-missing-designated-field-initializers -Wno-suggest-override -Wno-unnecessary-virtual-specifier -Wno-suggest-destructor-override -Wno-ms-bitfield-padding"
if [[ "$DARWIN_VERSION" == 27.3.0 ]]; then
  X_CFLAGS+=" -DX1E_ANE_COMPAT=1"
fi
if [[ "${X1E_KC_PROFILE:-legacy}" == 26C60 ]]; then
  X_CFLAGS+=" -DX1E_KC_26C60=1"
fi
LDX="-Wl,-no_fixup_chains -Wl,-threaded_starts_section"

run_kbuild() {
  local ld_archives="$1"
  local archive_deps="$2"
  make -C "$T" build SDKROOT=iphoneos ARCH_CONFIGS=ARM64 \
    MACHINE_CONFIGS=BCM2837 KERNEL_CONFIGS="$KCONF" KDKROOT="$X/kdk" \
    CFLAGS_EXTRA="$X_CFLAGS" \
    "start.o_SFLAGS_ADD=-DXNU_NATIVE_ARCH_TIMER=1" \
    "machine_routines.o_CFLAGS_ADD=-DXNU_VIRTUAL_TIMER_ONLY=1" \
    "pe_init.o_CFLAGS_ADD=-DXNU_DT_PANIC_REGION=1" \
    "startup.o_CFLAGS_ADD=-DXNU_NATIVE_TRUST_CACHE=${XNU_NATIVE_TRUST_CACHE:-0}" \
    "copyio.o_CFLAGS_ADD=-march=armv8.1-a" \
    "pcb.o_CFLAGS_ADD=-march=armv8.1-a" \
    "platform_tests.o_CFLAGS_ADD=-march=armv8.1-a" \
    LD_KERNEL_ARCHIVES="$ld_archives" \
    XNU_EXTERNAL_KERNEL_ARCHIVES="$archive_deps" \
    ARCH_STRING_FOR_CURRENT_MACHINE_CONFIG=arm64e LARGE_MEMORY_DEFINE=-UARM_LARGE_MEMORY \
    ARM64_LINK_ADDR=0xfffffff007004000 ARM64_PLKSEG_ADDR=0xfffffff004004000 \
    DEPLOYMENT_TARGET_FLAGS="-miphoneos-version-min=26.0 -DXNU_TARGET_OS_OSX" \
    DEPLOYMENT_LINKER_FLAGS="-Wl,-ios_version_min,26.0" \
    RC_DARWIN_KERNEL_VERSION="$DARWIN_VERSION" RC_ProjectSourceVersion=12377.121.6 \
    BUILD_LTO=0 BOUND_CHECKS=0 BUILD_WERROR=0 MAKEJOBS="-j$JOBS" -k \
    OBJROOT="$OBJ" SYMROOT="$SYM" DSTROOT="$DST"
}

if [ ! -e "$OBJDIR/iokit/${KCONF}/IOPlatformExpert.cpo.json" ]; then
  echo "==> [Phase 1/3] Compiling XNU objects (first pass before platform libs)..."
  run_kbuild "$LDX -L$FH -lfirehose_kernel" "" > "$WORK/build-bootstrap-${KCONF_LC}.log" 2>&1 || true
fi

[ -e "$OBJDIR/iokit/${KCONF}/IOPlatformExpert.cpo.json" ] || {
  echo "ERROR: IOPlatformExpert.cpo.json was not generated; inspect $WORK/build-bootstrap-${KCONF_LC}.log" >&2
  exit 1
}

echo "==> [Phase 2/3] Compiling ArmDTPlatform and ArmCpu static libraries..."
python3 - "$OBJDIR/iokit/${KCONF}/IOPlatformExpert.cpo.json" "$PLAT" "$WORK/platform" <<'PY'
import json
import os
import subprocess
import sys
from pathlib import Path

recipe_path = Path(sys.argv[1])
plat_dir = Path(sys.argv[2])
plat_out = Path(sys.argv[3])
record = json.JSONDecoder().raw_decode(recipe_path.read_text())[0]

def compile_cpp(name: str, src: Path, obj: Path):
    cmd, args, idx = [], record["arguments"], 0
    while idx < len(args):
        v = args[idx]
        if v == record["file"]:
            cmd.append(str(src))
        elif v == "-o":
            cmd += ["-o", str(obj)]
            idx += 1
        elif v in ("-MF", "-MJ", "-MT", "-MQ"):
            idx += 1
        elif v == "-Xclang" and args[idx + 1].startswith("-W"):
            idx += 1
        elif v not in ("-MD", "-MMD", "-MP", "-g") and not v.startswith("-W"):
            cmd.append(v)
        idx += 1
    cmd += [
        "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
        "-Wno-c99-designator", "-Wno-reorder-init-list",
        "-Wno-deprecated-enum-enum-conversion", "-Wno-unnecessary-virtual-specifier",
        "-Wno-missing-designated-field-initializers", "-Wno-unused-but-set-global",
        "-Wno-unknown-warning-option",
    ]
    res = subprocess.run(cmd, cwd=record["directory"], capture_output=True, text=True)
    if res.returncode != 0:
        sys.stderr.write(res.stdout + res.stderr)
        sys.exit(res.returncode)
    print(f"  compiled {name}: {obj}")

for name in ("ArmDTPlatform", "ArmCpu"):
    src = plat_dir / name / f"{name}.cpp"
    (plat_out / name).mkdir(parents=True, exist_ok=True)
    obj = plat_out / name / f"{name}.o"
    lib = plat_out / name / f"lib{name}.a"
    compile_cpp(name, src, obj)
    if lib.exists():
        lib.unlink()
    subprocess.run(["/usr/bin/llvm-ar", "rcs", str(lib), str(obj)], check=True)
PY

DT_LIB="$WORK/platform/ArmDTPlatform/libArmDTPlatform.a"
CPU_LIB="$WORK/platform/ArmCpu/libArmCpu.a"

echo "==> [Phase 3/3] Linking standalone X1E80100 kernel-x1e.macho..."
set +e
run_kbuild "$LDX -L$FH -lfirehose_kernel -Wl,-force_load,$DT_LIB -Wl,-force_load,$CPU_LIB" "$DT_LIB $CPU_LIB" > "$WORK/build-${KCONF_LC}.log" 2>&1
rc=$?
set -e

grep -a -v "warning:" "$WORK/build-${KCONF_LC}.log" | grep -a -E "error:|Undefined|^  \"|duplicate" | cut -c1-200 | head -n 30 || true
if [ "$rc" != 0 ]; then
  echo "ERROR: kernel link failed ($rc). See $WORK/build-${KCONF_LC}.log" >&2
  exit "$rc"
fi

MACH_OUT="$OBJDIR/mach.${KCONF_LC}.bcm2837.unstripped.noctf"
grep -aqF "Darwin Kernel Version $DARWIN_VERSION:" "$MACH_OUT" || {
  echo "ERROR: unexpected Darwin release in $MACH_OUT" >&2
  exit 1
}
KERNEL_OUT="${KERNEL_OUT:-$OUT_EFI/kernel-x1e.macho}"
mkdir -p "$(dirname "$KERNEL_OUT")"
cp -f "$MACH_OUT" "$KERNEL_OUT"
ls -lh "$KERNEL_OUT"
