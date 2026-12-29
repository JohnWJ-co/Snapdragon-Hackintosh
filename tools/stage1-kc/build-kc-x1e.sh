#!/usr/bin/env bash
# 在本仓库 build/xnu-x1e/ 与 build/efi/ 下独立构建阶段 1.3 MH_FILESET Kernel Collection：
# 1. 确保基础内核已编译（含 mockfs），用 kc27-layout.py 计算 KC 段布局 segaddrs.sh / segaddrs.json；
# 2. 开启 XNU_NATIVE_TRUST_CACHE=1 并注入 XNU_KC_SEGADDRS 链接 kernel-x1e-kc.macho（若段槽移动自动二次重链）；
# 3. 编译净室 X1ESoftwareAES 原生 kext 对象并生成本地 JSON 描述文件；
# 4. 合成 build/efi/kc-x1e.macho（MH_FILESET）与 build/efi/kc-x1e.macho.adt。
# 27.3 候选用 X1E_KC_PROFILE=26C60，对照用 26C60-control，产物在 build/xnu-x1e/<配置>/efi。
# 启用三口 USB4 / 雷电 4 驱动：先用 tools/usb4/extract-uc-fw.sh 提取固件，再加 X1E_USB4=1。
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
DVM="${DVM_DIR:-$HOME/Documents/Github/xnulinux-dvm}"
source "$ROOT/tools/stage1-kernel/x1e-profile.sh"
export PYTHONDONTWRITEBYTECODE=1

# 每台机器自己的序列号、MAC 前缀与磁盘布局（tools/gen-identity.py + tools/detect-disk-layout.py 生成）
MACHINE_ENV="${X1E_MACHINE_ENV:-$ROOT/config/machine.env}"
[ -f "$MACHINE_ENV" ] || { echo "ERROR: missing $MACHINE_ENV (cp config/machine.env.example config/machine.env, then run tools/gen-identity.py and tools/detect-disk-layout.py)" >&2; exit 1; }
set -a; source "$MACHINE_ENV"; set +a
for v in X1E_SERIAL X1E_MLB X1E_ECID X1E_MAC_PREFIX X1E_ROOT_UUID X1E_BOOT_UUID X1E_APFS_CONTAINER_UUID \
         X1E_NVME_SAFE_FIRST X1E_NVME_SAFE_LAST X1E_NVME_LOG_RING_LBA; do
  [ -n "${!v:-}" ] || { echo "ERROR: $v is empty in $MACHINE_ENV" >&2; exit 1; }
done
LAA_PREFIX="$(echo "$X1E_MAC_PREFIX" | awk -F: '{printf "0x%s,0x%s,0x%s,0x%s", $1, $2, $3, $4}')"
export X1E_KEXT_DEFINES="-DX1E_LAA_PREFIX=$LAA_PREFIX -DX1E_NVME_SAFE_FIRST=${X1E_NVME_SAFE_FIRST}ULL -DX1E_NVME_SAFE_LAST=${X1E_NVME_SAFE_LAST}ULL -DX1E_NVME_LOG_RING_LBA=${X1E_NVME_LOG_RING_LBA}ULL -DX1E_APFS_CONTAINER_UUID='\"${X1E_APFS_CONTAINER_UUID}\"'"

if grep -q '^xnu ' /proc/modules 2>/dev/null; then
  echo "ERROR: hosted xnu.ko is currently running; refusing heavy KC build." >&2
  exit 1
fi

[ -f "$KC27_BIN" ] || { echo "ERROR: missing Apple macOS 27 kernelcache at $KC27_BIN" >&2; exit 1; }
if [[ "${X1E_KC_PROFILE:-legacy}" == 26C60 ]]; then
  echo "96d4d0ca6f528aebf92d6ed4cd6c0abce454d044f85d0c89cb117187ff771c3c  $KC27_BIN" | sha256sum -c -
fi
mkdir -p "$WORK" "$OUT_EFI"

KCONF="${KERNEL_CONFIG:-DEVELOPMENT}"
KCONF_LC="${KCONF,,}"
KCONF_SUFFIX=""
if [ "$KCONF" != "DEVELOPMENT" ]; then KCONF_SUFFIX="-${KCONF_LC}"; fi
KC_KERNEL="$WORK/kernel-x1e-kc${KCONF_SUFFIX}.macho"
SEG_SH="$WORK/segaddrs${KCONF_SUFFIX}.sh"
SEG_JSON="$WORK/segaddrs${KCONF_SUFFIX}.json"

# One-switch shortcut for full 3-port USB4 / Thunderbolt 4 KC build (requires local build/usb4/x1e-usb4-uc.bin).
if [ "${X1E_USB4:-0}" = "1" ]; then
  export X1E_USB4_U1=1 X1E_USB4_FW_CHECK=1 X1E_USB4_ID_CHECK=1 X1E_USB4_COLD_CHECK=1 X1E_USB4_HANDOFF=1 X1E_USB4_R1=1
fi
USB4_ADDON=()
if [ "${X1E_USB4_U1:-0}" = "1" ]; then
  [[ "${X1E_KC_PROFILE:-legacy}" == 26C60 ]] || { echo 'USB4 U1 requires X1E_KC_PROFILE=26C60' >&2; exit 1; }
fi
if [ "${X1E_USB4_FW_CHECK:-0}" = "1" ]; then
  [[ "${X1E_USB4_U1:-0}" == 1 && "${WIFI_ADDON:-1}" == 1 ]] || {
    echo 'USB4 firmware check requires X1E_USB4_U1=1 and WIFI_ADDON=1' >&2; exit 1; }
  USB4_ADDON+=(--usb4-uc)
fi
if [ "${X1E_USB4_ID_CHECK:-0}" = "1" ] && [ "${X1E_USB4_FW_CHECK:-0}" != "1" ]; then
  echo 'USB4 identity check requires X1E_USB4_FW_CHECK=1' >&2; exit 1
fi
if [ "${X1E_USB4_COLD_CHECK:-0}" = "1" ] && [ "${X1E_USB4_ID_CHECK:-0}" != "1" ]; then
  echo 'USB4 cold check requires X1E_USB4_ID_CHECK=1' >&2; exit 1
fi
if [ "${X1E_USB4_HANDOFF:-0}" = "1" ] && [ "${X1E_USB4_COLD_CHECK:-0}" != "1" ] && [ "${X1E_USB4_PORT2:-0}" != "1" ]; then
  echo 'USB4 handoff requires X1E_USB4_COLD_CHECK=1' >&2; exit 1
fi
if [ "${X1E_USB4_R1:-0}" = "1" ] && [ "${X1E_USB4_HANDOFF:-0}" != "1" ]; then
  echo 'USB4 R1 requires X1E_USB4_HANDOFF=1' >&2; exit 1
fi
if [ "${X1E_USB4_PORT2:-0}" = "1" ]; then
  [[ "${X1E_USB4_U1:-0}" == 1 && "${X1E_USB4_FW_CHECK:-0}" == 0 && "${WIFI_ADDON:-1}" == 1 ]] || {
    echo 'Port 2 requires X1E_USB4_U1=1, X1E_USB4_FW_CHECK=0, WIFI_ADDON=1' >&2; exit 1; }
fi
USB4_DIR="$ROOT/tools/stage1-kc/native-usb4"
USB4_OUT="$WORK/native-kexts${KCONF_SUFFIX}/X1EUsb4"
export USB4_DIR USB4_OUT
mkdir -p "$USB4_OUT"

if [[ "$DARWIN_VERSION" == 27.3.0 ]]; then
  [[ -s "$OUT_EFI/kc-x1e${KCONF_SUFFIX}.macho.trustcache" ]] || {
    echo "Run tools/build-trustcache.py --ipsw <26C60 IPSW> --out $OUT_EFI/kc-x1e${KCONF_SUFFIX}.macho.trustcache first" >&2
    exit 1
  }
fi

# 保留核心 kext 闭包（corecrypto、pthread、AppleImage4、AMFI、sandbox、quarantine、apfs、hfs 等）
# 提前在此处按 profile 计算完整保留清单，确保 [2/5] kc_layout_x1e.py 与 [5/5] kc_build_x1e.py 使用同一清单。
# FairPlayIOKit is retained by default on 26C60 (macOS 27.3); on legacy (kc27.bin 27.2) keep it
# opt-in via X1E_KEEP_FAIRPLAY=1 (guarded by member-segment overlap checks) to preserve the
# known-good legacy default profile.
KEEP_FILTER_FAIRPLAY=0
if [[ "${X1E_KC_PROFILE:-legacy}" != "26C60" && "${X1E_KEEP_FAIRPLAY:-0}" != "1" ]]; then
  KEEP_FILTER_FAIRPLAY=1
fi
# smbfs/nfs on legacy kc27.bin with DEVELOPMENT XNU (0043=0) can overlap kernel __TEXT_EXEC
# as it grows backwards. Exclude them on legacy unless explicitly requested via X1E_KEEP_NETFS=1
# (guarded by member-segment overlap checks).
KEEP_FILTER_NETFS=0
if [[ "${X1E_KC_PROFILE:-legacy}" != "26C60" && "${X1E_KEEP_NETFS:-0}" != "1" ]]; then
  KEEP_FILTER_NETFS=1
  echo "==> Filtering com.apple.filesystems.{smbfs,nfs}: legacy kc27.bin DEVELOPMENT __TEXT_EXEC can overlap smbfs; set X1E_KEEP_NETFS=1 only if kernel fits without overlap"
fi
mapfile -t KEEP_KEXTS < <(
  grep -v '^#' "$ROOT/tools/stage1-kc/kc-keep-x1e.txt" | \
    awk 'NF' | \
    if [ "$KEEP_FILTER_FAIRPLAY" = "1" ]; then grep -vx 'com\.apple\.driver\.FairPlayIOKit'; else cat; fi | \
    if [ "$KEEP_FILTER_NETFS" = "1" ]; then grep -vxE 'com\.apple\.filesystems\.(smbfs|nfs)'; else cat; fi
)
EXTRA_DI=(
  com.apple.driver.DiskImages
  com.apple.driver.DiskImages.FileBackingStore
  com.apple.driver.DiskImages.KernelBacked
  com.apple.driver.DiskImages.RAMBackingStore
  com.apple.driver.DiskImages.ReadWriteDiskImage
  com.apple.driver.DiskImages.UDIFDiskImage
)

kernel_layout() {
  X1E_LAYOUT_KEEP_LIST="$(printf '%s\n' "${KEEP_KEXTS[@]}" "${EXTRA_DI[@]}")" \
    python3 "$ROOT/tools/stage1-kc/kc_layout_x1e.py" "$DVM" "$KC27_BIN" "$1" --write "$SEG_SH"
}

if [ "${KC_ONLY:-0}" != "1" ] || [ ! -f "$KC_KERNEL" ] || [ ! -f "$SEG_JSON" ]; then
  echo "==> [1/5] Building standalone kernel-x1e.macho (with mockfs) to measure segment sizes..."
  XNU_NATIVE_TRUST_CACHE=0 KERNEL_OUT="$OUT_EFI/kernel-x1e${KCONF_SUFFIX}.macho" \
    bash "$ROOT/tools/stage1-kernel/build-xnu-x1e.sh"

  echo "==> [2/5] Computing kc27 segment layout from kernel-x1e.macho..."
  kernel_layout "$OUT_EFI/kernel-x1e${KCONF_SUFFIX}.macho"

  echo "==> [3/5] Linking segmented KC kernel (XNU_NATIVE_TRUST_CACHE=1)..."
  XNU_NATIVE_TRUST_CACHE=1 XNU_KC_SEGADDRS="$(bash "$SEG_SH")" KERNEL_OUT="$KC_KERNEL" \
    bash "$ROOT/tools/stage1-kernel/build-xnu-x1e.sh"

  # 校验重链后的分段内核是否使布局偏移发生变化；若变化则用新 segaddrs 再链一次确保 100% 吻合
  SEG_BEFORE="$(sha256sum "$SEG_SH" | awk '{print $1}')"
  kernel_layout "$KC_KERNEL"
  SEG_AFTER="$(sha256sum "$SEG_SH" | awk '{print $1}')"
  if [ "$SEG_BEFORE" != "$SEG_AFTER" ]; then
    echo "==> Segment layout shifted after first KC link; relinking kernel-x1e-kc.macho..."
    XNU_NATIVE_TRUST_CACHE=1 XNU_KC_SEGADDRS="$(bash "$SEG_SH")" KERNEL_OUT="$KC_KERNEL" \
      bash "$ROOT/tools/stage1-kernel/build-xnu-x1e.sh"
    kernel_layout "$KC_KERNEL"
    if [[ "$(sha256sum "$SEG_SH" | awk '{print $1}')" != "$SEG_AFTER" ]]; then
      echo 'ERROR: kernel segment layout did not converge' >&2
      exit 1
    fi
  fi
fi

grep -aqF "Darwin Kernel Version $DARWIN_VERSION:" "$KC_KERNEL" || {
  echo "ERROR: wrong Darwin release in $KC_KERNEL, rebuild without KC_ONLY" >&2
  exit 1
}

echo "==> [4/5] Compiling clean-room X1ESoftwareAES and X1EPlatformStandIn native kexts..."
RECIPE="$WORK/obj/${KCONF}_ARM64_BCM2837/iokit/${KCONF}/IOPlatformExpert.cpo.json"
AES_SRC="$ROOT/tools/stage1-kc/native-aes/X1ESoftwareAES.cpp"
STANDIN_SRC="$ROOT/tools/stage1-kc/native-aes/X1EPlatformStandIn.cpp"
AES_INC="$ROOT/tools/stage1-kc/native-aes"
AES_OUT="$WORK/native-kexts${KCONF_SUFFIX}/X1ESoftwareAES"
STANDIN_OUT="$WORK/native-kexts${KCONF_SUFFIX}/X1EPlatformStandIn"
NVME_SRC="$ROOT/tools/stage1-kc/native-nvme/X1ENVMeBlock.cpp"
NVME_OUT="$WORK/native-kexts${KCONF_SUFFIX}/X1ENVMeBlock"
DISP_SRC="$ROOT/tools/stage1-kc/native-display/X1EGopDisplay.cpp"
DISP_INC="$ROOT/tools/stage1-kc/native-display"
DISP_OUT="$WORK/native-kexts${KCONF_SUFFIX}/X1EGopDisplay"
METAL_SRC="$ROOT/tools/stage1-kc/native-display/X1ECpuMetal.cpp"
METAL_OUT="$WORK/native-kexts${KCONF_SUFFIX}/X1ECpuMetal"
EAN_SRC="$ROOT/tools/stage1-kc/native-aes/X1EEAN.cpp"
EAN_OUT="$WORK/native-kexts${KCONF_SUFFIX}/X1EEAN"
NET_SRC="$ROOT/tools/stage1-kc/native-display/X1EEthernet.cpp"
NET_OUT="$WORK/native-kexts${KCONF_SUFFIX}/X1EEthernet"
HID_DIR="$ROOT/tools/stage1-kc/native-input"
HID_OUT="$WORK/native-kexts${KCONF_SUFFIX}/X1EI2CHID"
USB_SRC="$ROOT/tools/stage1-kc/native-usb/X1EUsbXhci.cpp"
USB_OUT="$WORK/native-kexts${KCONF_SUFFIX}/X1EUsbXhci"
GPU_PROBE_SRC="$ROOT/tools/stage1-kc/native-gpu/X1EAdrenoProbe.cpp"
GPU_PROBE_OUT="$WORK/native-kexts${KCONF_SUFFIX}/X1EAdrenoProbe"
WIFI_PROBE_SRC="$ROOT/tools/stage1-kc/native-wifi/X1EWifiProbe.cpp"
WIFI_PROBE_OUT="$WORK/native-kexts${KCONF_SUFFIX}/X1EWifiProbe"
export WIFI_PROBE_SRC WIFI_PROBE_OUT
WIFI_OUT="$WORK/native-kexts${KCONF_SUFFIX}/X1EWifi"
export WIFI_OUT ROOT
mkdir -p "$WIFI_OUT"
BT_DIR="$ROOT/tools/stage1-kc/native-bt"
BT_OUT="$WORK/native-kexts${KCONF_SUFFIX}/X1EBluetooth"
export BT_DIR BT_OUT
mkdir -p "$BT_OUT"
if [[ "$DARWIN_VERSION" == 27.3.0 ]]; then
  CDSP_DIR="$ROOT/tools/stage1-kc/native-cdsp"
  CDSP_OUT="$WORK/native-kexts${KCONF_SUFFIX}/X1ECdspNpu"
  export CDSP_DIR CDSP_OUT
  mkdir -p "$CDSP_OUT"
fi
CAMERA_DIR="$ROOT/tools/stage1-kc/native-camera"
CAMERA_OUT="$WORK/native-kexts${KCONF_SUFFIX}/X1ECamera"
export CAMERA_DIR CAMERA_OUT
if [[ -n "${X1E_CAMERA_LINUX:-}" ]]; then
  mkdir -p "$CAMERA_OUT"
  sensor="$X1E_CAMERA_LINUX/drivers/media/i2c/ov02c10.c"
  phy="$X1E_CAMERA_LINUX/drivers/media/platform/qcom/camss/camss-csiphy-3ph-1-0.c"
  echo "dad178adde33b0c5f5e179830187e2a42bddb7fa40686ce1a7b906caf14346d3  $sensor" | sha256sum -c -
  echo "7b1fc8f45d02bd861455ab90ca509e3a688e1714290121e6f7319c8a10091d71  $phy" | sha256sum -c -
  python3 "$CAMERA_DIR/gen-ov02c10-regs.py" "$sensor" "$CAMERA_OUT/X1ECameraOv02c10Regs.h"
  python3 "$CAMERA_DIR/gen-csiphy-x1e-lanes.py" "$phy" "$CAMERA_OUT/X1ECameraCsiphyLanes.h"
fi
# Stage 5 W4: Ath12kWifi (GPL-2.0, independent component) objects; prepared once in build/ath12k/src
python3 -I "$ROOT/tools/stage5-wifi/build-ath12k-objs.py" --incremental-awdl
SDK_KERN_INC="$DVM/toolchains/sdks/MacOSX26.1.sdk/System/Library/Frameworks/Kernel.framework/Headers"
NET_INC="$WORK/inc-net"
mkdir -p "$AES_OUT" "$STANDIN_OUT" "$NVME_OUT" "$DISP_OUT" "$METAL_OUT" "$EAN_OUT" "$NET_OUT" "$HID_OUT" "$USB_OUT" "$GPU_PROBE_OUT" "$WIFI_PROBE_OUT" "$NET_INC/IOKit"
# X1EEthernet needs Apple's open-source IONetworkingFamily-188 headers (APSL-2.0); the SDK's copy lacks the reserved
# vtable slots it links against (_RESERVEDIONetworkController5 ...). Fetched once into build/.
NET_HEADERS="${IONETWORKING_DIR:-$ROOT/build/IONetworkingFamily-188}"
if [ ! -f "$NET_HEADERS/IOEthernetController.h" ]; then
  git clone -q --depth 1 --branch IONetworkingFamily-188 https://github.com/apple-oss-distributions/IONetworkingFamily.git "$NET_HEADERS"
fi
if [ ! -e "$NET_INC/IOKit/network" ]; then
  ln -s "$NET_HEADERS" "$NET_INC/IOKit/network"
fi
if [ ! -f "$USB_OUT/OriginalUsbXhciABI.h" ]; then
  python3 "$ROOT/refs/lenzhang_UniXNU-xiaomipad8pro/tooling/k27/xhci-abi.py" header \
    --abi "$ROOT/refs/lenzhang_UniXNU-xiaomipad8pro/data/usb-xhci/abi-26C5035r-mac17j.json" \
    --out "$USB_OUT"
fi

python3 - "$RECIPE" "$AES_SRC" "$STANDIN_SRC" "$AES_INC" "$AES_OUT" "$STANDIN_OUT" "$NVME_SRC" "$NVME_OUT" "$SDK_KERN_INC" "$DISP_SRC" "$DISP_INC" "$DISP_OUT" "$METAL_SRC" "$METAL_OUT" "$EAN_SRC" "$EAN_OUT" "$NET_SRC" "$NET_OUT" "$NET_INC" "$HID_DIR" "$HID_OUT" "$USB_SRC" "$USB_OUT" "$GPU_PROBE_SRC" "$GPU_PROBE_OUT" <<'PY'
import json
import os
import shlex
import subprocess
import sys
from pathlib import Path

recipe_path = Path(sys.argv[1])
aes_src = Path(sys.argv[2]).resolve()
standin_src = Path(sys.argv[3]).resolve()
inc_dir = Path(sys.argv[4]).resolve()
aes_out = Path(sys.argv[5]).resolve()
standin_out = Path(sys.argv[6]).resolve()
nvme_src = Path(sys.argv[7]).resolve()
nvme_out = Path(sys.argv[8]).resolve()
sdk_kern_inc = Path(sys.argv[9]).resolve()
disp_src = Path(sys.argv[10]).resolve()
disp_inc = Path(sys.argv[11]).resolve()
disp_out = Path(sys.argv[12]).resolve()
metal_src = Path(sys.argv[13]).resolve()
metal_out = Path(sys.argv[14]).resolve()
ean_src = Path(sys.argv[15]).resolve()
ean_out = Path(sys.argv[16]).resolve()
net_src = Path(sys.argv[17]).resolve()
net_out = Path(sys.argv[18]).resolve()
net_inc = Path(sys.argv[19]).resolve()
hid_dir = Path(sys.argv[20]).resolve()
hid_out = Path(sys.argv[21]).resolve()
usb_src = Path(sys.argv[22]).resolve()
usb_out = Path(sys.argv[23]).resolve()

record = json.JSONDecoder().raw_decode(recipe_path.read_text())[0]

def compile_obj(src_path: Path, obj_path: Path, extra_flags=None, is_c: bool = False):
    cmd, args, idx = [], record["arguments"], 0
    while idx < len(args):
        val = args[idx]
        if val == record["file"]:
            if is_c:
                cmd += ["-x", "c", "-std=gnu11"]
            cmd.append(str(src_path))
        elif val == "-o":
            cmd += ["-o", str(obj_path)]
            idx += 1
        elif val in ("-MF", "-MJ", "-MT", "-MQ"):
            idx += 1
        elif val == "-Xclang" and args[idx + 1].startswith("-W"):
            idx += 1
        elif is_c and (val.startswith("-std=") or val in ("-fapple-kext", "-fno-exceptions", "-fno-rtti", "-fcheck-new", "-fno-use-cxa-atexit", "-faligned-allocation") or val.startswith("-stdlib=")):
            pass
        elif is_c and val == "-x":
            idx += 1
        elif val not in ("-MD", "-MMD", "-MP", "-g") and not val.startswith("-W"):
            cmd.append(val)
        idx += 1

    cmd += [
        "-I", str(net_inc),
        "-I", str(inc_dir),
        "-I", str(disp_inc),
        "-isystem", str(sdk_kern_inc),
        "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
        "-Wno-c99-designator", "-Wno-reorder-init-list",
        "-Wno-deprecated-enum-enum-conversion", "-Wno-unnecessary-virtual-specifier",
        "-Wno-missing-designated-field-initializers", "-Wno-unused-but-set-global",
        "-Wno-unknown-warning-option",
    ]
    cmd += shlex.split(os.environ.get("X1E_KEXT_DEFINES", ""))
    if extra_flags:
        cmd += extra_flags
    env = dict(os.environ, CCC_OVERRIDE_OPTIONS="+-Wno-error=missing-designated-field-initializers")
    res = subprocess.run(cmd, cwd=record["directory"], capture_output=True, text=True, env=env)
    if res.returncode != 0:
        sys.stderr.write(res.stdout + res.stderr)
        sys.exit(res.returncode)
    print(f"  compiled {src_path.name} -> {obj_path}")

aes_obj = aes_out / "X1ESoftwareAES.o"
compile_obj(aes_src, aes_obj)
(aes_out / "objects.json").write_text(json.dumps([str(aes_obj)], indent=2) + "\n")
(aes_out / "X1ESoftwareAES.json").write_text(json.dumps({
    "name": "X1ESoftwareAES",
    "bundle": "com.x1e.driver.SoftwareAES",
    "version": "1.0.0",
    "objects": str(aes_out / "objects.json"),
    "start": "_x1e_native_aes_start",
    "stop": "_x1e_native_aes_stop",
    "libraries": {
        "com.apple.iokit.IOCryptoAcceleratorFamily": "1.0.0",
        "com.apple.kpi.bsd": "18.0.0",
        "com.apple.kpi.iokit": "18.0.0",
        "com.apple.kpi.libkern": "18.0.0",
        "com.apple.kpi.mach": "18.0.0",
        "com.apple.kpi.private": "18.0.0",
        "com.apple.kpi.unsupported": "18.0.0"
    },
    "personalities": {
        "X1ESoftwareAES": {
            "CFBundleIdentifier": "com.x1e.driver.SoftwareAES",
            "IOClass": "X1ESoftwareAES",
            "IOProviderClass": "IOResources",
            "IOResourceMatch": "IOBSD",
            "IOProbeScore": 1000,
            "IOMatchCategory": "X1ESoftwareAES"
        }
    },
    "vtable": {
        "class": "X1ESoftwareAES",
        "base": "IOAESAccelerator",
        "base_kext": "com.apple.iokit.IOCryptoAcceleratorFamily",
        "slots": 285,
        "ignore_slots": [16]
    }
}, indent=2) + "\n")

standin_obj = standin_out / "X1EPlatformStandIn.o"
compile_obj(standin_src, standin_obj)
(standin_out / "objects.json").write_text(json.dumps([str(standin_obj)], indent=2) + "\n")
(standin_out / "X1EPlatformStandIn.json").write_text(json.dumps({
    "name": "X1EPlatformStandIn",
    "bundle": "com.x1e.driver.PlatformStandIn",
    "version": "1.0.0",
    "objects": str(standin_out / "objects.json"),
    "start": "_x1e_standin_start",
    "stop": "_x1e_standin_stop",
    "stands_in_for": [
        "com.apple.driver.AppleARMPlatform",
        "com.apple.driver.AppleSMC",
        "com.apple.driver.AppleIISController",
        "com.apple.driver.AppleAudioClockLibs"
    ],
    "libraries": {
        "com.apple.kpi.iokit": "18.0.0",
        "com.apple.kpi.libkern": "18.0.0"
    },
    "personalities": {}
}, indent=2) + "\n")

# stage 2.2a: read-only NVMe IOBlockStorageDevice (adopts SN740 after ExitBootServices, publishes /dev/disk0)
nvme_obj = nvme_out / "X1ENVMeBlock.o"
compile_obj(nvme_src, nvme_obj)
(nvme_out / "objects.json").write_text(json.dumps([str(nvme_obj)], indent=2) + "\n")
(nvme_out / "X1ENVMeBlock.json").write_text(json.dumps({
    "name": "X1ENVMeBlock",
    "bundle": "com.x1e.driver.NVMeBlock",
    "version": "1.0.0",
    "objects": str(nvme_out / "objects.json"),
    "start": "_x1e_nvme_block_start",
    "stop": "_x1e_nvme_block_stop",
    "libraries": {
        "com.apple.iokit.IOStorageFamily": "1.0.0",
        "com.apple.kpi.bsd": "18.0.0",
        "com.apple.kpi.iokit": "18.0.0",
        "com.apple.kpi.libkern": "18.0.0",
        "com.apple.kpi.mach": "18.0.0",
        "com.apple.kpi.private": "18.0.0",
        "com.apple.kpi.unsupported": "18.0.0"
    },
    "personalities": {
        "X1ENVMeBlock": {
            "CFBundleIdentifier": "com.x1e.driver.NVMeBlock",
            "IOClass": "X1ENVMeBlock",
            "IOProviderClass": "IOResources",
            "IOResourceMatch": "IOKit",
            "IOMatchCategory": "X1ENVMeBlock"
        }
    }
}, indent=2) + "\n")

# stage 3.1: bare-metal GOP display (IOMobileFramebufferLegacy) + software Metal device (XnuCpuMetal)
disp_obj = disp_out / "X1EGopDisplay.o"
handoff_flags = ["-DX1E_USB4_HANDOFF=1"] if os.environ.get("X1E_USB4_HANDOFF") == "1" else []
port2_observer = os.environ.get("X1E_USB4_PORT2") == "1"
if port2_observer:
    handoff_flags = ["-DX1E_USB4_HANDOFF=1", "-DX1E_USB4_PORT2=1"]
disp_flags = handoff_flags.copy()
if os.environ.get("X1E_KC_PROFILE") == "26C60":
    disp_flags.append("-DX1E_IOMFB_26C60=1")
compile_obj(disp_src, disp_obj, extra_flags=disp_flags)
disp_objs = [str(disp_obj)]
for c_name in ("QcomGlink.c", "QcomMdt.c", "QcomQmp.c", "QcomRpmh.c", "QcomSmem.c", "QcomSmp2p.c", "QcomQrtr.c", "X1EAdspFw.c", "X1EFastRpcCore.c"):
    c_src = disp_src.parent / c_name
    c_obj = disp_out / (Path(c_name).stem + ".o")
    compile_obj(c_src, c_obj, is_c=True)
    disp_objs.append(str(c_obj))
for c_name in ("X1EGpr.c", "X1EAudioReach.c"):
    c_src = disp_src.parent.parent / "native-audio" / c_name
    c_obj = disp_out / (Path(c_name).stem + ".o")
    compile_obj(c_src, c_obj, is_c=True)
    disp_objs.append(str(c_obj))
for c_name in ("X1EVpu33Hfi.c",):
    c_src = disp_src.parent.parent / "native-video" / c_name
    c_obj = disp_out / (Path(c_name).stem + ".o")
    compile_obj(c_src, c_obj, is_c=True)
    disp_objs.append(str(c_obj))
(disp_out / "objects.json").write_text(json.dumps(disp_objs, indent=2) + "\n")
(disp_out / "X1EGopDisplay.json").write_text(json.dumps({
    "name": "X1EGopDisplay",
    "bundle": "com.x1e.driver.GopDisplay",
    "version": "1.0.0",
    "objects": str(disp_out / "objects.json"),
    "start": "_x1e_gop_display_start",
    "stop": "_x1e_gop_display_stop",
    "stands_in_for": [
        "com.apple.driver.AppleSMC"
    ],
    "libraries": {
        "com.apple.iokit.IOAVFamily": "1.0.0",
        "com.apple.iokit.IOHIDFamily": "2.0.0",
        "com.apple.iokit.IOMobileGraphicsFamily": "1.0.0",
        "com.apple.iokit.IOSurface": "1.0",
        "com.apple.kpi.bsd": "18.0.0",
        "com.apple.kpi.iokit": "18.0.0",
        "com.apple.kpi.libkern": "18.0.0",
        "com.apple.kpi.mach": "18.0.0",
        "com.apple.kpi.private": "18.0.0",
        "com.apple.kpi.unsupported": "18.0.0"
    },
    "personalities": {
        "AppleParavirtGPU": {
            "CFBundleIdentifier": "com.x1e.driver.GopDisplay",
            "IOClass": "AppleParavirtGPU",
            "IOProviderClass": "IOPlatformDevice",
            "IONameMatch": "paravirtualizedgraphics,gpu"
        },
        "XnuDisplay": {
            "CFBundleIdentifier": "com.x1e.driver.GopDisplay",
            "IOClass": "AppleParavirtDisplay",
            "IOProviderClass": "AppleParavirtGPU"
        },
        "X1EAmbientLightService": {
            "CFBundleIdentifier": "com.x1e.driver.GopDisplay",
            "IOClass": "X1EAmbientLightService",
            "IOProviderClass": "IOHIDInterface",
            "PrimaryUsagePage": 32,
            "PrimaryUsage": 65,
            "VendorID": 1452,
            "HIDServiceSupport": True,
            "IOCFPlugInTypes": {
                "0516B563-B15B-11DA-96EB-0014519758EF": "AppleHIDALSService.kext/Contents/PlugIns/AppleHIDALS.plugin"
            }
        }
    },
    "vtable": {
        "class": "XnuDisplay",
        "base": "IOMobileFramebufferLegacy",
        "base_kext": "com.apple.iokit.IOMobileGraphicsFamily",
        "slots": 483,
        "ignore_slots": [16]
    }
}, indent=2) + "\n")

metal_obj = metal_out / "X1ECpuMetal.o"
compile_obj(metal_src, metal_obj)
(metal_out / "objects.json").write_text(json.dumps([str(metal_obj)], indent=2) + "\n")
(metal_out / "X1ECpuMetal.json").write_text(json.dumps({
    "name": "X1ECpuMetal",
    "bundle": "com.x1e.driver.CpuMetal",
    "version": "1.0.0",
    "objects": str(metal_out / "objects.json"),
    "start": "_x1e_cpumetal_start",
    "stop": "_x1e_cpumetal_stop",
    "libraries": {
        "com.apple.iokit.IOGraphicsFamily": "1.0.0b1",
        "com.apple.kpi.iokit": "18.0.0",
        "com.apple.kpi.libkern": "18.0.0",
        "com.apple.kpi.mach": "18.0.0"
    },
    "personalities": {
        "X1ECpuMetal": {
            "CFBundleIdentifier": "com.x1e.driver.CpuMetal",
            "IOClass": "XnuCpuMetalAccelerator",
            "IOProviderClass": "IOResources",
            "IOResourceMatch": "IOKit",
            "IOMatchCategory": "IOAccelerator",
            "MetalPluginName": "XnuCpuMetal",
            "MetalPluginClassName": "XnuCpuMetalDevice"
        }
    },
    "vtable": {
        "class": "XnuCpuMetalAccelerator",
        "base": "IOAccelerator",
        "base_kext": "com.apple.iokit.IOGraphicsFamily",
        "slots": 272,
        "ignore_slots": [16]
    }
}, indent=2) + "\n")

ean_obj = ean_out / "X1EEAN.o"
compile_obj(ean_src, ean_obj)
(ean_out / "objects.json").write_text(json.dumps([str(ean_obj)], indent=2) + "\n")
(ean_out / "X1EEAN.json").write_text(json.dumps({
    "name": "X1EEAN",
    "bundle": "com.x1e.driver.EAN",
    "version": "1.0.0",
    "objects": str(ean_out / "objects.json"),
    "start": "_x1e_ean_start",
    "stop": "_x1e_ean_stop",
    "libraries": {
        "com.apple.iokit.AppleVirtIOStorage": "1.0.0",
        "com.apple.driver.AppleVirtualPlatform": "1.0.0",
        "com.apple.kpi.bsd": "18.0.0",
        "com.apple.kpi.iokit": "18.0.0",
        "com.apple.kpi.libkern": "18.0.0",
        "com.apple.kpi.mach": "18.0.0",
        "com.apple.kpi.private": "18.0.0",
        "com.apple.kpi.unsupported": "18.0.0"
    },
    "personalities": {
        "X1E ReadOnly SysCfg": {
            "CFBundleIdentifier": "com.x1e.driver.EAN",
            "IOClass": "AppleDiagnosticDataAccessReadOnly",
            "IOProviderClass": "IOResources",
            "IOResourceMatch": "IOKit",
            "IOMatchCategory": "AppleDiagnosticDataAccessReadOnly"
        },
        "X1EEAN": {
            "CFBundleIdentifier": "com.x1e.driver.EAN",
            "IOClass": "X1EEAN",
            "IOProviderClass": "IOResources",
            "IOResourceMatch": "IOKit",
            "IOMatchCategory": "X1EEAN"
        }
    }
}, indent=2) + "\n")

net_obj = net_out / "X1EEthernet.o"
compile_obj(net_src, net_obj)
(net_out / "objects.json").write_text(json.dumps([str(net_obj)], indent=2) + "\n")
(net_out / "X1EEthernet.json").write_text(json.dumps({
    "name": "X1EEthernet",
    "bundle": "com.x1e.driver.Ethernet",
    "version": "1.0.0",
    "objects": str(net_out / "objects.json"),
    "start": "_x1e_ethernet_start",
    "stop": "_x1e_ethernet_stop",
    "libraries": {
        "com.apple.iokit.IONetworkingFamily": "1.0.0b1",
        "com.apple.kpi.bsd": "18.0.0",
        "com.apple.kpi.iokit": "18.0.0",
        "com.apple.kpi.libkern": "18.0.0",
        "com.apple.kpi.mach": "18.0.0",
        "com.apple.kpi.private": "18.0.0",
        "com.apple.kpi.unsupported": "18.0.0"
    },
    "personalities": {
        "X1EEthernet": {
            "CFBundleIdentifier": "com.x1e.driver.Ethernet",
            "IOClass": "X1EEthernet",
            "IOProviderClass": "IOResources",
            "IOResourceMatch": "IOBSD",
            "IOMatchCategory": "X1EEthernet"
        }
    },
    "patch_personalities": {
        "com.apple.iokit.IOTimeSyncFamily": {
            "IOTimeSyncRootService": {
                "IOResourceMatch": "X1EEthernet"
            }
        }
    },
    "vtable": [{
        "class": "X1EEthernet",
        "base": "IOEthernetController",
        "base_kext": "com.apple.iokit.IONetworkingFamily",
        "slots": 400,
        "ignore_slots": [16]
    }, {
        "class": "X1EWifiInterface",
        "base": "IOEthernetInterface",
        "base_kext": "com.apple.iokit.IONetworkingFamily",
        "slots": 346,
        "ignore_slots": [16]
    }]
}, indent=2) + "\n")

# stage 3.2: GENI I2C HID keyboard + Precision Touchpad / Apple Multitouch driver (MIT, adapted from SnapI2CHID)
hid_flags = ["-I", str(hid_dir), "-I", str(hid_dir / "include"), "-Wno-sign-compare", "-Wno-missing-field-initializers"]
if os.environ.get("X1E_TRACKPAD_TEST") == "1":
    hid_flags.append("-DX1E_TRACKPAD_TEST=1")
hid_objs = []
hid_cpp_obj = hid_out / "SnapI2CHID.o"
compile_obj(hid_dir / "SnapI2CHID.cpp", hid_cpp_obj, extra_flags=hid_flags + ["-DSNAP_I2C_HID_LATENCY=1"])
hid_objs.append(str(hid_cpp_obj))
for cname in ("geni-i2c", "hid-rdesc", "i2c-hid", "hid-keyboard", "hid-pointer", "hid-ptp", "hid-mt2"):
    c_obj = hid_out / f"{cname}.o"
    compile_obj(hid_dir / f"{cname}.c", c_obj, extra_flags=hid_flags, is_c=True)
    hid_objs.append(str(c_obj))
(hid_out / "objects.json").write_text(json.dumps(hid_objs, indent=2) + "\n")
(hid_out / "X1EI2CHID.json").write_text(json.dumps({
    "name": "X1EI2CHID",
    "bundle": "com.x1e.driver.I2CHID",
    "version": "1.0.0",
    "objects": str(hid_out / "objects.json"),
    "start": "_x1e_i2c_hid_start",
    "stop": "_x1e_i2c_hid_stop",
    "libraries": {
        "com.apple.iokit.IOHIDFamily": "2.0.0",
        "com.apple.kpi.bsd": "18.0.0",
        "com.apple.kpi.iokit": "18.0.0",
        "com.apple.kpi.libkern": "18.0.0",
        "com.apple.kpi.mach": "18.0.0",
        "com.apple.kpi.unsupported": "18.0.0"
    },
    "personalities": {
        "SnapI2CHIDBus": {
            "CFBundleIdentifier": "com.x1e.driver.I2CHID",
            "IOClass": "SnapI2CHIDBus",
            "IOProviderClass": "IOPlatformDevice",
            "IONameMatch": "snapintosh,geni-i2c-hid"
        }
    }
}, indent=2) + "\n")

# stage 3.3: Qualcomm X1E80100 DWC3 xHCI host controller bridge (AppleUSBXHCI 3-slot subclass + polled-IRQ nub)
usb_obj = usb_out / "X1EUsbXhci.o"
usb_abi = (usb_out / "OriginalUsbXhciABI.h").read_text()
# xhci-abi.py renders every slot it does not gate as opaque. X1EUsbXhci also overrides slots 418 / 420, whose
# real symbols in abi-26C5035r-mac17j.json are __ZN12AppleUSBXHCI9regRead32Eyj / __ZN12AppleUSBXHCI10regWrite32Eyjj
# (PORTSC filtering for the Type-C ports): name them here instead of in a hand-edited header.
for opaque, named in (("virtual void opaque418_122748();", "virtual uint32_t regRead32(uint64_t, uint32_t);"),
                      ("virtual void opaque420_269576();", "virtual void regWrite32(uint64_t, uint32_t, uint32_t);")):
    if usb_abi.count(opaque) == 1:
        usb_abi = usb_abi.replace(opaque, named)
    elif usb_abi.count(named) != 1:
        raise SystemExit(f"Unrecognized AppleUSBXHCI ABI slot: {opaque}")
device_slot = "virtual void opaque299_340410();"
if usb_abi.count(device_slot) != 1:
    raise SystemExit("Unrecognized AppleUSBXHCI device ABI")
usb_abi = usb_abi.replace(device_slot,
    "virtual IOUSBHostDevice *opaque299_226219(unsigned int, unsigned short, unsigned int);")
(usb_out / "X1EUsbXhciABI.h").write_text(usb_abi)
usb_flags = ["-I", str(usb_out), "-Wno-deprecated-declarations"] + handoff_flags
if os.environ.get("X1E_USB_TOUCH_TEST") == "1":
    usb_flags.append("-DX1E_USB_TOUCH_TEST=1")
compile_obj(usb_src, usb_obj, extra_flags=usb_flags)
# Remap synthetic opaque<slot>_* and inherited IOService override symbols in X1EUsbXhci.o directly to real AppleUSBXHCI/AppleUSBHostController symbols
abi_path = usb_src.parents[3] / "refs/lenzhang_UniXNU-xiaomipad8pro/data/usb-xhci/abi-26C5035r-mac17j.json"
abi_data = json.loads(abi_path.read_text())
nm_out = subprocess.check_output(["llvm-nm", "-u", str(usb_obj)], text=True)
import re as _re
# Build method-suffix -> real symbol map for slots inherited from AppleUSBHostController
svc_remap = {}
for slot_idx, (_, _, real_sym) in enumerate(abi_data["slots"]):
    if real_sym.startswith("__ZN22AppleUSBHostController"):
        svc_remap["__ZN12AppleUSBXHCI" + real_sym[len("__ZN22AppleUSBHostController"):]] = real_sym
    elif real_sym.startswith("__ZNK22AppleUSBHostController"):
        svc_remap["__ZNK12AppleUSBXHCI" + real_sym[len("__ZNK22AppleUSBHostController"):]] = real_sym
redefs = []
for line in nm_out.splitlines():
    sym = line.strip()
    m = _re.search(r"opaque(\d+)_", sym)
    if m:
        slot = int(m.group(1))
        real_sym = abi_data["slots"][slot][2]
        redefs.append(f"{sym} {real_sym}\n")
    elif sym in svc_remap:
        redefs.append(f"{sym} {svc_remap[sym]}\n")
redef_file = usb_out / "redefs.txt"
redef_file.write_text("".join(redefs))
subprocess.check_call(["llvm-objcopy", f"--redefine-syms={redef_file}", str(usb_obj)])
print(f"  remapped {len(redefs)} AppleUSBXHCI/AppleUSBHostController vtable symbols in {usb_obj.name}")
(usb_out / "objects.json").write_text(json.dumps([str(usb_obj)], indent=2) + "\n")
(usb_out / "X1EUsbXhci.json").write_text(json.dumps({
    "name": "X1EUsbXhci",
    "bundle": "com.x1e.driver.UsbXhci",
    "version": "1.0.0",
    "objects": str(usb_out / "objects.json"),
    "start": "_x1e_usb_xhci_start",
    "stop": "_x1e_usb_xhci_stop",
    "libraries": {
        "com.apple.driver.usb.AppleUSBXHCI": "1.2",
        "com.apple.iokit.IOHIDFamily": "2.0.0",
        "com.apple.kpi.bsd": "18.0.0",
        "com.apple.kpi.iokit": "18.0.0",
        "com.apple.kpi.libkern": "18.0.0",
        "com.apple.kpi.mach": "18.0.0",
        "com.apple.kpi.private": "18.0.0",
        "com.apple.kpi.unsupported": "18.0.0"
    },
    "personalities": {
        "X1EUsbManager": {
            "CFBundleIdentifier": "com.x1e.driver.UsbXhci",
            "IOClass": "X1EUsbManager",
            "IOProviderClass": "IOResources",
            "IOResourceMatch": "IOBSD",
            "IOMatchCategory": "X1EUsbManager"
        },
        "X1EUsbXhci": {
            "CFBundleIdentifier": "com.x1e.driver.UsbXhci",
            "IOClass": "X1EUsbXhci",
            "IOProviderClass": "X1EUsbXhciNub",
            "IOProbeScore": 1000
        },
        "X1EUsbTouchNative": {
            "CFBundleIdentifier": "com.x1e.driver.UsbXhci",
            "IOClass": "X1EUsbTouchNative",
            "IOProviderClass": "IOHIDInterface",
            "IOPropertyMatch": {
                "VendorID": 0x32d7,
                "ProductID": 0x10,
                "PrimaryUsagePage": 13,
                "PrimaryUsage": 4,
                "MaxInputReportSize": 64
            },
            "IOProbeScore": 100000
        },
        "X1EGenericUSBHID": {
            "CFBundleIdentifier": "com.apple.driver.usb.IOUSBHostHIDDevice",
            "IOClass": "IOUSBHostHIDDevice",
            "IOProviderClass": "IOUSBHostInterface",
            "bInterfaceClass": 3,
            "IOProbeScore": 10000
        }
    },
    "vtable": [{
        "class": "X1EUsbXhci",
        "base": "AppleUSBXHCI",
        "base_kext": "com.apple.driver.usb.AppleUSBXHCI",
        "slots": 427,
        "ignore_slots": [16]
    }, {
        "class": "X1EUsbTouchDevice",
        "base": "IOUSBHostDevice",
        "base_kext": "com.apple.iokit.IOUSBHostFamily",
        "slots": 420,
        "ignore_slots": [16]
    }, {
        "class": "X1EUsbTouchNative",
        "base": "IOHIDDevice",
        "base_kext": "com.apple.iokit.IOHIDFamily",
        "slots": 334,
        "ignore_slots": [16]
    }]
}, indent=2) + "\n")

# stage 4.1-4.3: Adreno X1-85 hardware probe & GMU/CP/SQE/ZAP bring-up
gpu_probe_src = Path(sys.argv[24]).resolve()
gpu_probe_dir = gpu_probe_src.parent
gpu_probe_out = Path(sys.argv[25]).resolve()
gpu_probe_obj = gpu_probe_out / "X1EAdrenoProbe.o"
gpu_gmu_src = gpu_probe_dir / "X1EAdrenoGmu.cpp"
gpu_gmu_obj = gpu_probe_out / "X1EAdrenoGmu.o"
gpu_cp_src = gpu_probe_dir / "X1EAdrenoCp.cpp"
gpu_cp_obj = gpu_probe_out / "X1EAdrenoCp.o"
gpu_svc_src = gpu_probe_dir / "X1EAdrenoService.cpp"
gpu_svc_obj = gpu_probe_out / "X1EAdrenoService.o"
gpu_fw_c = gpu_probe_out / "gen70500_fw_blobs.c"
gpu_fw_obj = gpu_probe_out / "gen70500_fw_blobs.o"

# Generate build-time firmware blobs from local /lib/firmware (never committed to git)
fw_specs = [
    ("x1e_gmu_fw", Path("/lib/firmware/qcom/gen70500_gmu.bin")),
    ("x1e_sqe_fw", Path("/lib/firmware/qcom/gen70500_sqe.fw")),
    ("x1e_zap_fw", Path("/lib/firmware/qcom/x1e80100/LENOVO/83ED/qcdxkmsuc8380.mbn")),
]
if not gpu_fw_c.exists():
    parts = ["#include <stdint.h>\n"]
    for sym, fpath in fw_specs:
        raw = fpath.read_bytes() if fpath.is_file() else b""
        parts.append(f"const uint32_t {sym}_size = {len(raw)}u;\n")
        parts.append(f"const uint8_t {sym}[] = {{\n")
        if raw:
            for i in range(0, len(raw), 16):
                chunk = raw[i:i+16]
                parts.append("  " + ",".join(f"0x{b:02x}" for b in chunk) + ",\n")
        else:
            parts.append("  0x00\n")
        parts.append("};\n")
    gpu_fw_c.write_text("".join(parts))

compile_obj(gpu_probe_src, gpu_probe_obj, extra_flags=[f"-I{gpu_probe_dir}"])
compile_obj(gpu_gmu_src, gpu_gmu_obj, extra_flags=[f"-I{gpu_probe_dir}"])
compile_obj(gpu_cp_src, gpu_cp_obj, extra_flags=[f"-I{gpu_probe_dir}"])
compile_obj(gpu_svc_src, gpu_svc_obj, extra_flags=[f"-I{gpu_probe_dir}"])
compile_obj(gpu_fw_c, gpu_fw_obj, is_c=True)
(gpu_probe_out / "objects.json").write_text(json.dumps([str(gpu_probe_obj), str(gpu_gmu_obj), str(gpu_cp_obj), str(gpu_svc_obj), str(gpu_fw_obj)], indent=2) + "\n")
(gpu_probe_out / "X1EAdrenoProbe.json").write_text(json.dumps({
    "name": "X1EAdrenoProbe",
    "bundle": "com.x1e.driver.AdrenoProbe",
    "version": "1.0.0",
    "objects": str(gpu_probe_out / "objects.json"),
    "start": "_x1e_adreno_probe_start",
    "stop": "_x1e_adreno_probe_stop",
    "libraries": {
        "com.apple.kpi.iokit": "18.0.0",
        "com.apple.kpi.libkern": "18.0.0",
        "com.apple.kpi.mach": "18.0.0",
        "com.apple.kpi.unsupported": "18.0.0"
    },
    "personalities": {
        "X1EAdrenoProbe": {
            "CFBundleIdentifier": "com.x1e.driver.AdrenoProbe",
            "IOClass": "X1EAdrenoProbe",
            "IOProviderClass": "IOResources",
            "IOResourceMatch": "IOBSD",
            "IOMatchCategory": "X1EAdrenoProbe"
        }
    }
}, indent=2) + "\n")

# stage 5 W0: WCN7850 / PCIe4 read-only probe
wifi_src = Path(os.environ["WIFI_PROBE_SRC"]).resolve()
wifi_out = Path(os.environ["WIFI_PROBE_OUT"]).resolve()
wifi_obj = wifi_out / "X1EWifiProbe.o"
compile_obj(wifi_src, wifi_obj)
(wifi_out / "objects.json").write_text(json.dumps([str(wifi_obj)], indent=2) + "\n")
(wifi_out / "X1EWifiProbe.json").write_text(json.dumps({
    "name": "X1EWifiProbe",
    "bundle": "com.x1e.driver.WifiProbe",
    "version": "1.0.0",
    "objects": str(wifi_out / "objects.json"),
    "start": "_x1e_wifi_probe_start",
    "stop": "_x1e_wifi_probe_stop",
    "libraries": {
        "com.apple.kpi.iokit": "18.0.0",
        "com.apple.kpi.libkern": "18.0.0",
        "com.apple.kpi.mach": "18.0.0",
        "com.apple.kpi.unsupported": "18.0.0"
    },
    "personalities": {
        "X1EWifiProbe": {
            "CFBundleIdentifier": "com.x1e.driver.WifiProbe",
            "IOClass": "X1EWifiProbe",
            "IOProviderClass": "IOResources",
            "IOResourceMatch": "IOKit",
            "IOMatchCategory": "X1EWifiProbe"
        }
    }
}, indent=2) + "\n")

# stage 5 W4: X1EWifi board kext + Ath12kWifi objects + firmware blobs
root = Path(os.environ["ROOT"])
wsrc = root / "tools/stage1-kc/native-wifi"
wout = Path(os.environ["WIFI_OUT"]).resolve()
wobj = wout / "X1EWifi.o"
compile_obj(wsrc / "X1EWifi.cpp", wobj, extra_flags=[f"-I{root}/build/ath12k/src/include"])
# W6: Apple80211 requests for airportd (menu-bar Wi-Fi); ported from UniXNU sheng WifiNet.cpp (BSD-2-Clause-Patent)
a80211_obj = wout / "X1EApple80211.o"
compile_obj(wsrc / "X1EApple80211.cpp", a80211_obj, extra_flags=[f"-I{root}/build/ath12k/src/include"])
# AirDrop A2: software AWDL (awdl0) bridge; ported from UniXNU sheng WifiAwdl.cpp (BSD-2-Clause-Patent)
awdl_obj = wout / "X1EWifiAwdl.o"
compile_obj(wsrc / "X1EWifiAwdl.cpp", awdl_obj, extra_flags=[f"-I{root}/build/ath12k/src/include"])
ath = json.loads((root / "build/ath12k/obj/objects.json").read_text())
(wout / "objects.json").write_text(json.dumps([str(wobj), str(a80211_obj), str(awdl_obj), *ath], indent=2) + "\n")
(wout / "X1EWifi.json").write_text(json.dumps({
    "name": "X1EWifi",
    "bundle": "com.x1e.driver.Wifi",
    "version": "1.0.0",
    "objects": str(wout / "objects.json"),
    "start": "_x1e_wifi_start",
    "stop": "_x1e_wifi_stop",
    "libraries": {
        "com.apple.kpi.iokit": "18.0.0",
        "com.apple.kpi.libkern": "18.0.0",
        "com.apple.kpi.mach": "18.0.0",
        "com.apple.kpi.bsd": "18.0.0",
        "com.apple.kpi.private": "18.0.0",
        "com.apple.kpi.unsupported": "18.0.0"
    },
    "personalities": {
        "X1EWifi": {
            "CFBundleIdentifier": "com.x1e.driver.Wifi",
            "IOClass": "X1EWifi",
            "IOProviderClass": "IOResources",
            "IOResourceMatch": "IOKit",
            "IOMatchCategory": "X1EWifi"
        }
    }
}, indent=2) + "\n")
print(f"  X1EWifi: {len(ath)} Ath12kWifi objects + board (firmware comes from the DarwinBoot addon)")

# stage 5 P2.1 (B0+B1+B2): X1EBluetooth (clean-room BSD GENI UART SE6 + WCN7850 QCA BT + /dev/cu.BLTH + H4)
bt_dir = Path(os.environ["BT_DIR"]).resolve()
bt_out = Path(os.environ["BT_OUT"]).resolve()
bt_uart_obj = bt_out / "X1EGeniUart.o"
bt_qca_obj = bt_out / "X1EQcaBt.o"
bt_h4_obj = bt_out / "X1EBtH4.o"
bt_tty_obj = bt_out / "X1EBtTty.o"
bt_cpp_obj = bt_out / "X1EBluetooth.o"
compile_obj(bt_dir / "X1EGeniUart.c", bt_uart_obj, extra_flags=[f"-I{bt_dir}"], is_c=True)
compile_obj(bt_dir / "X1EQcaBt.c", bt_qca_obj, extra_flags=[f"-I{bt_dir}"], is_c=True)
compile_obj(bt_dir / "X1EBtH4.c", bt_h4_obj, extra_flags=[f"-I{bt_dir}"], is_c=True)
compile_obj(bt_dir / "X1EBtTty.c", bt_tty_obj, extra_flags=[f"-I{bt_dir}"], is_c=True)
compile_obj(bt_dir / "X1EBluetooth.cpp", bt_cpp_obj, extra_flags=[f"-I{bt_dir}"])
(bt_out / "objects.json").write_text(json.dumps([str(bt_uart_obj), str(bt_qca_obj), str(bt_h4_obj), str(bt_tty_obj), str(bt_cpp_obj)], indent=2) + "\n")
(bt_out / "X1EBluetooth.json").write_text(json.dumps({
    "name": "X1EBluetooth",
    "bundle": "com.x1e.driver.Bluetooth",
    "version": "1.0.0",
    "objects": str(bt_out / "objects.json"),
    "start": "_x1e_bt_start",
    "stop": "_x1e_bt_stop",
    "libraries": {
        "com.apple.kpi.iokit": "18.0.0",
        "com.apple.kpi.libkern": "18.0.0",
        "com.apple.kpi.mach": "18.0.0",
        "com.apple.kpi.bsd": "18.0.0",
        "com.apple.kpi.private": "18.0.0",
        "com.apple.kpi.unsupported": "18.0.0"
    },
    "personalities": {
        "X1EBluetooth": {
            "CFBundleIdentifier": "com.x1e.driver.Bluetooth",
            "IOClass": "X1EBluetooth",
            "IOProviderClass": "IOResources",
            "IOResourceMatch": "IOKit",
            "IOMatchCategory": "X1EBluetooth"
        }
    }
}, indent=2) + "\n")

if os.environ.get("X1E_KC_PROFILE") in ("26C60", "26C60-control"):
    # Stage 6 N1+: X1ECdspNpu (clean-room Hexagon CDSP 45 TOPS NPU PAS + GLINK FastRPC + APPS SMMU driver)
    cdsp_dir = Path(os.environ["CDSP_DIR"]).resolve()
    cdsp_out = Path(os.environ["CDSP_OUT"]).resolve()
    cdsp_objs = []
    for c_src in (
        cdsp_dir / "X1ECdspCore.c",
        disp_inc / "X1EFastRpcCore.c",
        disp_inc / "QcomGlink.c",
        disp_inc / "QcomMdt.c",
        disp_inc / "QcomQmp.c",
        disp_inc / "QcomRpmh.c",
        disp_inc / "QcomSmem.c",
        disp_inc / "QcomSmp2p.c",
        disp_inc / "X1EAdspFw.c",
    ):
        c_obj = cdsp_out / (c_src.stem + ".o")
        compile_obj(c_src, c_obj, extra_flags=[f"-I{cdsp_dir}", f"-I{disp_inc}"], is_c=True)
        cdsp_objs.append(str(c_obj))
    cdsp_svc_obj = cdsp_out / "X1ECdspService.o"
    compile_obj(cdsp_dir / "X1ECdspService.cpp", cdsp_svc_obj, extra_flags=[f"-I{cdsp_dir}", f"-I{disp_inc}"])
    cdsp_objs.append(str(cdsp_svc_obj))
    (cdsp_out / "objects.json").write_text(json.dumps(cdsp_objs, indent=2) + "\n")
    (cdsp_out / "X1ECdspNpu.json").write_text(json.dumps({
        "name": "X1ECdspNpu",
        "bundle": "com.x1e.driver.CdspNpu",
        "version": "1.0.0",
        "objects": str(cdsp_out / "objects.json"),
        "start": "_x1e_cdsp_start",
        "stop": "_x1e_cdsp_stop",
        "libraries": {
            "com.apple.iokit.IOSurface": "1.0",
            "com.apple.kpi.iokit": "18.0.0",
            "com.apple.kpi.libkern": "18.0.0",
            "com.apple.kpi.mach": "18.0.0",
            "com.apple.kpi.bsd": "18.0.0",
            "com.apple.kpi.private": "18.0.0",
            "com.apple.kpi.unsupported": "18.0.0"
        },
        "personalities": {
            "X1ECdspNpu": {
                "CFBundleIdentifier": "com.x1e.driver.CdspNpu",
                "IOClass": "X1ECdspNpu",
                "IOProviderClass": "IOResources",
                "IOResourceMatch": "IOKit",
                "IOMatchCategory": "X1ECdspNpu",
                "IOUserClientClass": "X1ECdspUserClient"
            },
            "H11ANEIn": {
                "CFBundleIdentifier": "com.x1e.driver.CdspNpu",
                "IOClass": "H11ANEIn",
                "IOProviderClass": "IOResources",
                "IOResourceMatch": "IOKit",
                "IOMatchCategory": "H11ANEIn",
                "IOUserClientClass": "H11ANEInUserClient"
            },
            "ANEDriver": {
                "CFBundleIdentifier": "com.x1e.driver.CdspNpu",
                "IOClass": "ANEDriver",
                "IOProviderClass": "IOResources",
                "IOResourceMatch": "IOKit",
                "IOMatchCategory": "ANEDriver",
                "IOUserClientClass": "H11ANEInUserClient"
            }
        }
    }, indent=2) + "\n")

if os.environ.get("X1E_CAMERA_LINUX"):
    # Stage 5 C1-C2: X1ECamera (clean-room OV02C10 / CCI1 camera ladder; inert unless boot-arg x1e-camera)
    camera_dir = Path(os.environ["CAMERA_DIR"]).resolve()
    camera_out = Path(os.environ["CAMERA_OUT"]).resolve()
    camera_objs = []
    cam_rpmh_obj = camera_out / "QcomRpmh.o"
    compile_obj(disp_inc / "QcomRpmh.c", cam_rpmh_obj, extra_flags=[f"-I{camera_out}", f"-I{camera_dir}", f"-I{disp_inc}"], is_c=True)
    camera_objs.append(str(cam_rpmh_obj))
    cam_svc_obj = camera_out / "X1ECamera.o"
    compile_obj(camera_dir / "X1ECamera.cpp", cam_svc_obj, extra_flags=[f"-I{camera_out}", f"-I{camera_dir}", f"-I{disp_inc}"])
    camera_objs.append(str(cam_svc_obj))
    (camera_out / "objects.json").write_text(json.dumps(camera_objs, indent=2) + "\n")
    (camera_out / "X1ECamera.json").write_text(json.dumps({
        "name": "X1ECamera",
        "bundle": "com.x1e.driver.Camera",
        "version": "1.0.0",
        "objects": str(camera_out / "objects.json"),
        "start": "_x1e_camera_start",
        "stop": "_x1e_camera_stop",
        "libraries": {
            "com.apple.kpi.iokit": "18.0.0",
            "com.apple.kpi.libkern": "18.0.0",
            "com.apple.kpi.mach": "18.0.0",
            "com.apple.kpi.bsd": "18.0.0",
            "com.apple.kpi.private": "18.0.0",
            "com.apple.kpi.unsupported": "18.0.0"
        },
        "personalities": {
            "X1ECamera": {
                "CFBundleIdentifier": "com.x1e.driver.Camera",
                "IOClass": "X1ECamera",
                "IOProviderClass": "IOResources",
                "IOResourceMatch": "IOKit",
                "IOMatchCategory": "X1ECamera"
            }
        }
    }, indent=2) + "\n")

# USB4 / Thunderbolt 4: X1EUsb4 (clean-room Host Router + XDomain/ThunderboltIP; inert unless boot-arg x1e-usb4)
if os.environ.get("X1E_USB4_U1") == "1":
    usb4_dir = Path(os.environ["USB4_DIR"]).resolve()
    usb4_out = Path(os.environ["USB4_OUT"]).resolve()
    usb4_objs = []
    usb4_svc_obj = usb4_out / "X1EUsb4.o"
    usb4_flags = [f"-I{usb4_dir}", f"-I{disp_inc}"] + handoff_flags
    if os.environ.get("X1E_USB4_FW_CHECK") == "1":
        usb4_flags.append("-DX1E_USB4_FW_CHECK=1")
    if os.environ.get("X1E_USB4_ID_CHECK") == "1":
        usb4_flags.append("-DX1E_USB4_ID_CHECK=1")
    if os.environ.get("X1E_USB4_COLD_CHECK") == "1":
        usb4_flags.append("-DX1E_USB4_COLD_CHECK=1")
    if os.environ.get("X1E_USB4_R1") == "1":
        usb4_flags.append("-DX1E_USB4_R1=1")
        if os.environ.get("X1E_USB4_LAB") == "1":
            usb4_flags.append("-DX1E_USB4_LAB=1")
        if not port2_observer:
            usb4_flags.append(f"-I{net_inc}")
        usb4_rpmh_obj = usb4_out / "QcomRpmh.o"
        compile_obj(disp_inc / "QcomRpmh.c", usb4_rpmh_obj, extra_flags=[f"-I{usb4_dir}", f"-I{disp_inc}"], is_c=True)
        usb4_objs.append(str(usb4_rpmh_obj))
    compile_obj(usb4_dir / ("X1EUsb4Observer.cpp" if port2_observer else "X1EUsb4.cpp"), usb4_svc_obj, extra_flags=usb4_flags)
    usb4_objs.append(str(usb4_svc_obj))
    (usb4_out / "objects.json").write_text(json.dumps(usb4_objs, indent=2) + "\n")
    usb4_libs = {
        "com.apple.kpi.iokit": "18.0.0",
        "com.apple.kpi.libkern": "18.0.0",
        "com.apple.kpi.mach": "18.0.0",
        "com.apple.kpi.bsd": "18.0.0",
        "com.apple.kpi.private": "18.0.0",
        "com.apple.kpi.unsupported": "18.0.0"
    }
    usb4_manifest = {
        "name": "X1EUsb4",
        "bundle": "com.x1e.driver.Usb4",
        "version": "1.0.0",
        "objects": str(usb4_out / "objects.json"),
        "start": "_x1e_usb4_start",
        "stop": "_x1e_usb4_stop",
        "libraries": usb4_libs,
        "personalities": {
            "X1EUsb4": {
                "CFBundleIdentifier": "com.x1e.driver.Usb4",
                "IOClass": "X1EUsb4",
                "IOProviderClass": "IOResources",
                "IOResourceMatch": "IOKit",
                "IOMatchCategory": "X1EUsb4"
            }
        }
    }
    if os.environ.get("X1E_USB4_R1") == "1" and not port2_observer:
        usb4_libs["com.apple.iokit.IONetworkingFamily"] = "1.0.0b1"
        usb4_libs["com.apple.iokit.IOStorageFamily"] = "1.0.0"
        # 雷电盒先以 USB 存储枚举时占住接口，等 USB4 接管（X1EUsb4UsbHold.h）
        usb4_manifest["personalities"]["X1EUsb4UsbHoldASM246x"] = {
            "CFBundleIdentifier": "com.x1e.driver.Usb4",
            "IOClass": "X1EUsb4UsbHold",
            "IOProviderClass": "IOUSBHostInterface",
            "idVendor": 0x174C,
            "idProduct": 0x2463,
            "bInterfaceNumber": 0,
            "bConfigurationValue": 1,
            "IOProbeScore": 100000,
        }
        usb4_manifest["vtable"] = [
            {
                "class": "X1EUsb4Net",
                "base": "IOEthernetController",
                "base_kext": "com.apple.iokit.IONetworkingFamily",
                "slots": 400,
                "ignore_slots": [16]
            },
            {
                "class": "X1EUsb4NvmeBlock",
                "base": "IOBlockStorageDevice",
                "base_kext": "com.apple.iokit.IOStorageFamily",
                "slots": 150,
                "ignore_slots": [16]
            }
        ]
    (usb4_out / "X1EUsb4.json").write_text(json.dumps(usb4_manifest, indent=2) + "\n")

PY

echo "==> [5/5] Assembling MH_FILESET Kernel Collection in $OUT_EFI..."
KC_OUT="$OUT_EFI/kc-x1e${KCONF_SUFFIX}.macho"
EXTRA_NATIVE=()
if [[ "$DARWIN_VERSION" == 27.3.0 ]]; then
  EXTRA_NATIVE+=("$CDSP_OUT/X1ECdspNpu.json")
fi
if [[ -n "${X1E_CAMERA_LINUX:-}" ]]; then
  EXTRA_NATIVE+=("$CAMERA_OUT/X1ECamera.json")
fi
if [[ "${X1E_USB4_U1:-0}" == 1 ]]; then
  EXTRA_NATIVE+=("$USB4_OUT/X1EUsb4.json")
fi
SEGADDRS_JSON="$SEG_JSON" DVM_DIR="$DVM" \
  python3 "$ROOT/tools/stage1-kc/kc_build_x1e.py" \
  "$KC27_BIN" "$KC_KERNEL" "$KC_OUT" \
  --keep "${KEEP_KEXTS[@]}" "${EXTRA_DI[@]}" \
  --native "$AES_OUT/X1ESoftwareAES.json" "$EAN_OUT/X1EEAN.json" "$NVME_OUT/X1ENVMeBlock.json" "$NET_OUT/X1EEthernet.json" "$DISP_OUT/X1EGopDisplay.json" "$METAL_OUT/X1ECpuMetal.json" "$HID_OUT/X1EI2CHID.json" "$USB_OUT/X1EUsbXhci.json" "$GPU_PROBE_OUT/X1EAdrenoProbe.json" "$BT_OUT/X1EBluetooth.json" "$WIFI_OUT/X1EWifi.json" "${EXTRA_NATIVE[@]}" > "$WORK/kc-build${KCONF_SUFFIX}.log" 2>&1

grep -E "Unresolv|Error|not defined|lack|wrote|Traceback|vtable slot|conflict" "$WORK/kc-build${KCONF_SUFFIX}.log" | cut -c1-240 || true
if [[ "$DARWIN_VERSION" == 27.3.0 ]] && grep -Eq ': [1-9][0-9]* problem slots' "$WORK/kc-build${KCONF_SUFFIX}.log"; then
  echo 'ERROR: incompatible kext vtable' >&2
  exit 1
fi
# DarwinBoot 要求 KC 顶层与 com.apple.kernel 成员的 cpusubtype 完全相同（1.3 首测 Load Error 的原因）
python3 "$ROOT/tools/stage1-kc/kc_fix_subtype.py" "$KC_OUT"
ls -lh "$KC_OUT"

# Stage 5 W4: WCN7850 firmware travels as the DarwinBoot addon (<kernel>.gpuaddon + /chosen/memory-map/GpuAddon).
# The .gpuaddon must be deployed next to the KC whenever the ADT has the placeholder (WIFI_ADDON=0 builds neither).
ADT_ADDON=()
ADT_SOC=()
# Opt-in SoC/board profile for the ADT (default x1e80100-83ed = 12-core 32 GiB); e.g. X1E_SOC=x1p-64-100-16g.
if [[ -n "${X1E_SOC:-}" ]]; then
  ADT_SOC=(--soc "$X1E_SOC")
fi
rm -f "$OUT_EFI/kc-x1e${KCONF_SUFFIX}.macho.gpuaddon"
if [ "${WIFI_ADDON:-1}" = "1" ]; then
  # W5: wpa_supplicant + launchd job + install script ride in the addon (served by X1EWifi as sysctl debug.x1e_wifi_*)
  bash "$ROOT/tools/stage5-wifi/build-supplicant-macos.sh" > "$WORK/supplicant-build.log" 2>&1 || { cat "$WORK/supplicant-build.log"; exit 1; }
  python3 -I "$ROOT/tools/stage5-wifi/make-wifi-addon.py" "${USB4_ADDON[@]}" "$OUT_EFI/kc-x1e${KCONF_SUFFIX}.macho.gpuaddon"
  ADT_ADDON=(--addon)
fi
# X1E_ADT_GAMUT=sRGB is a workaround for systems where WindowServer asks for a 10-bit two-plane (b3a8)
# framebuffer and aborts in a loop. Unset or empty keeps the gamut of the identity profile (Rec2020 on 27.3).
ADT_GAMUT=()
[ -z "${X1E_ADT_GAMUT:-}" ] || ADT_GAMUT=(--display-gamut "$X1E_ADT_GAMUT")
python3 "$ROOT/tools/stage1-kernel/build_x1e_adt.py" --for-kc --no-ramdisk --window-gib 8 --lp-sip0 0x802 --identity "${X1E_ADT_IDENTITY:-Mac17,11}" "${ADT_SOC[@]}" "${ADT_GAMUT[@]}" "${ADT_ADDON[@]}" --output "$OUT_EFI/kc-x1e${KCONF_SUFFIX}.macho.adt"
llvm-nm -n --defined-only "$KC_KERNEL" > "$WORK/kc-x1e${KCONF_SUFFIX}.nm"
if [[ "$DARWIN_VERSION" == 27.3.0 ]]; then
  verify_args=(--apple-kc "$KC27_BIN")
  if [[ "$X1E_KC_PROFILE" == 26C60-control ]]; then
    verify_args+=(--control)
  fi
  if [[ "${X1E_USB4_U1:-0}" == 1 ]]; then
    verify_args+=(--usb4-u1)
  fi
  DVM_DIR="$DVM" python3 -B "$ROOT/tools/stage1-kc/verify_26c60.py" "${verify_args[@]}" "$KC_OUT"
else
  python3 -B "$ROOT/tools/stage1-kc/verify_stage1_kc.py" --kc-only "$KC_OUT"
  TC_OUT="$OUT_EFI/kc-x1e${KCONF_SUFFIX}.macho.trustcache"
  TC_26C60_SRC="$OUT_EFI/kc-x1e-26C60-menubar.trustcache"
  if [[ "${X1E_PRESERVE_TRUSTCACHE:-0}" == "1" ]] || { [[ -s "$TC_OUT" ]] && [[ ! -f "$TC_26C60_SRC" ]]; }; then
    python3 -B "$ROOT/tools/stage1-kc/verify_stage1_kc.py" --trustcache-only "$TC_OUT"
    echo "==> Preserved existing validated trustcache: $TC_OUT"
  else
    python3 -B "$ROOT/tools/stage1-kc/desktop_payload.py" "$KC_OUT" --source "$TC_26C60_SRC"
  fi
fi
echo "==> KC and ADT build complete!"
