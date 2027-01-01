#!/usr/bin/env python3
"""Clean, standalone builder for the EL2 V5 kernel collection and staging folder.

Produces a package equivalent to el2-cpugpu-r1 (89 members, 0048..0052 + PR 137/145 +
IONVRAM + AppleVPBootPolicy) strictly from build/xnu-v4/ (prepared by prepare_v4_tree.sh),
without depending on any historical staging folders (el2-ios-mirror-r2/stage, el2-bt3b-p7a,
el2-e0a-stage, k8k9-stage) or hard-coded target-machine LBAs/MACs.

All per-machine identity and disk-layout values are read from --machine-env (default:
$X1E_MACHINE_ENV or config/machine.env). Output goes strictly to --out-dir (default:
build/el2-v5-clean/).
"""
import argparse
import hashlib
import json
import importlib.util
import os
import pathlib
import re
import shutil
import struct
import subprocess as sp
import sys
import tempfile
import tomllib
import urllib.error
import urllib.request

ROOT = pathlib.Path(__file__).resolve().parents[2]
HERE = pathlib.Path(__file__).resolve().parent

PIN_TCBLAUNCH_SHA256 = "885c62b80b14567c7b67aa547fe8bee1a09dc5214bf3f7c995fdcd1d45b76564"
PIN_TCBLAUNCH_SIZE = 884888
TCBLAUNCH_MSDL_URL = "https://msdl.microsoft.com/download/symbols/tcblaunch.exe/85536BB3f4000/tcblaunch.exe"
PIN_APPLE_KC_SHA256 = "96d4d0ca6f528aebf92d6ed4cd6c0abce454d044f85d0c89cb117187ff771c3c"

EL2_V5_ARGS = (
    r"el2boot.efi \EFI\UniXNU\EL2B\tcblaunch-1.exe \EFI\UniXNU\EL2B\darwinboot-el2.efi "
    r"\EFI\UniXNU\EL2B\xnu-el2.macho - x1e-monitor=1 -v vc-text=1 cpus=12 sheng-smp=1 "
    "x1e-setway=2 rootauth=0 amfi_get_out_of_my_way=1 lp-sip0=2050 droidvm-display-hz=90 "
    "droidvm-timebase-hz=24000000 ca-free-wakeup=1 ca-triple-buffer=1 x1e-panic-wait=60 "
    "x1e-boot-wdog=300 x1e-hid-irq=2 x1e-touch-native=2 x1e-report-secs=60 "
    "k27-deny-exec=/usr/libexec/ospredictiond memory-outside=1 outside-bs=0 "
    "outside-splash-tail=0 x1e-wifi-probe=0 x1e-wifi-bufpool-mib=8 x1e-wifi-aj=2 "
    "x1e-wifi-irq=1 x1e-gpu-preempt=0 x1e-gpu-dcvs=1 x1e-gpu-dcvs-min=2 "
    "x1e-gpu-dcvs-swap-opp=6 x1e-gpu-anim-opp=10 x1e-gpu-cboost=11 x1e-gpu-irq=1 "
    "x1e-native-metal=1 x1e-fb-bgra=1 x1e-gpu-va-gib=7 x1e-gpu-actlr=0x303 "
    "x1e-dpu-flip=2 x1e-dpu-irq=2 x1e-dpu-90hz=2 x1e-dpr=2 x1e-scale=1 x1e-dpu-pcc=1 "
    "x1e-dpu-10bit=1 x1e-cpufreq=3 x1e-memlat=1 x1e-bt=4 x1e-bt-irq=1 x1e-bt-vsc-shim=1 "
    "x1e-bt-lemask=1 x1e-awdl=1 x1e-bt-coex=1 x1e-awdl-dp=4 x1e-awdl-dpbulk=24"
)

REQUIRED_ENV_KEYS = (
    "X1E_SERIAL",
    "X1E_MLB",
    "X1E_ECID",
    "X1E_MAC_PREFIX",
    "X1E_ROOT_UUID",
    "X1E_BOOT_UUID",
    "X1E_APFS_CONTAINER_UUID",
    "X1E_NVME_SAFE_FIRST",
    "X1E_NVME_SAFE_LAST",
    "X1E_NVME_LOG_RING_LBA",
)

# Apple's own modules that X1E_KC_GROUPS adds, separated by commas. None by default.
KC_GROUPS = {
    "USB": ["com.apple.iokit.IOSCSIArchitectureModelFamily", "com.apple.iokit.IOSCSIBlockCommandsDevice",
            "com.apple.iokit.IOSCSIReducedBlockCommandsDevice", "com.apple.iokit.IOSCSIMultimediaCommandsDevice",
            "com.apple.iokit.IOCDStorageFamily", "com.apple.iokit.IODVDStorageFamily", "com.apple.iokit.IOBDStorageFamily",
            "com.apple.iokit.IOUSBMassStorageDriver", "com.apple.driver.AppleUSBMassStorageInterfaceNub"],
    "DMG": ["com.apple.driver.AppleDiskImages2", "com.apple.driver.DiskImages", "com.apple.driver.DiskImages.FileBackingStore",
            "com.apple.driver.DiskImages.KernelBacked", "com.apple.driver.DiskImages.RAMBackingStore",
            "com.apple.driver.DiskImages.ReadWriteDiskImage", "com.apple.driver.DiskImages.UDIFDiskImage", "com.apple.kec.Compression"],
    "NET": ["com.apple.kec.Compression", "com.apple.kext.triggers", "com.apple.filesystems.smbfs", "com.apple.filesystems.nfs"],
    # Two of Apple's dexts (IOUserDockChannelSerial, IOUserBluetoothSerialDriver) need it. Without it IOUserResources stays busy,
    # the registry never goes quiet, and IOKit keeps external IOMedia hidden from user space.
    "SER": ["com.apple.driver.driverkit.serial"],
}
EXTRA_KEEP = list(dict.fromkeys(m for g in os.environ.get("X1E_KC_GROUPS", "").split(",") if g for m in KC_GROUPS[g]))

EXPECTED_89_MEMBERS = frozenset(EXTRA_KEEP) | frozenset({
    "com.apple.AppleFSCompression.AppleFSCompressionTypeDataless",
    "com.apple.AppleFSCompression.AppleFSCompressionTypeZlib",
    "com.apple.AppleSystemPolicy",
    "com.apple.IOTextEncryptionFamily",
    "com.apple.driver.AppleARMPlatform",
    "com.apple.driver.AppleAudioClockLibs",
    "com.apple.driver.AppleCallbackPowerSource",
    "com.apple.driver.AppleEffaceableStorage",
    "com.apple.driver.AppleHIDKeyboard",
    "com.apple.driver.AppleHIDMouse",
    "com.apple.driver.AppleIISController",
    "com.apple.driver.AppleInputDeviceSupport",
    "com.apple.driver.AppleM2ScalerCSCDriver",
    "com.apple.driver.AppleMobileFileIntegrity",
    "com.apple.driver.AppleMultitouchDriver",
    "com.apple.driver.AppleOnboardSerial",
    "com.apple.driver.AppleTopCaseHIDEventDriver",
    "com.apple.driver.AppleUSBHIDMouse",
    "com.apple.driver.AppleUSBHostMergeProperties",
    "com.apple.driver.AppleVPCredentialManager",
    "com.apple.driver.AppleVPKeyStore",
    "com.apple.driver.AppleVirtIO",
    "com.apple.driver.AppleVirtualPlatform",
    "com.apple.driver.FairPlayIOKit",
    "com.apple.driver.IODARTFamily",
    "com.apple.driver.IOSlaveProcessor",
    "com.apple.driver.mDNSOffloadUserClient",
    "com.apple.driver.usb.AppleUSBCommon",
    "com.apple.driver.usb.AppleUSBHostCompositeDevice",
    "com.apple.driver.usb.AppleUSBHostDeviceSupport",
    "com.apple.driver.usb.AppleUSBHub",
    "com.apple.driver.usb.AppleUSBXHCI",
    "com.apple.driver.usb.IOUSBHostHIDDevice",
    "com.apple.driver.usb.cdc",
    "com.apple.driver.usb.cdc.ncm",
    "com.apple.driver.usb.networking",
    "com.apple.filesystems.apfs",
    "com.apple.filesystems.hfs.kext",
    "com.apple.filesystems.lifs",
    "com.apple.iokit.AppleVirtIOStorage",
    "com.apple.iokit.CoreAnalyticsFamily",
    "com.apple.iokit.IOAVFamily",
    "com.apple.iokit.IOAccessoryManager",
    "com.apple.iokit.IOAudio2Family",
    "com.apple.iokit.IOBluetoothFamily",
    "com.apple.iokit.IOCECFamily",
    "com.apple.iokit.IOCryptoAcceleratorFamily",
    "com.apple.iokit.IOGraphicsFamily",
    "com.apple.iokit.IOHDCPFamily",
    "com.apple.iokit.IOHIDFamily",
    "com.apple.iokit.IOMobileGraphicsFamily",
    "com.apple.iokit.IONetworkingFamily",
    "com.apple.iokit.IOPCIFamily",
    "com.apple.iokit.IOPortFamily",
    "com.apple.iokit.IOReportFamily",
    "com.apple.iokit.IOSerialFamily",
    "com.apple.iokit.IOSkywalkFamily",
    "com.apple.iokit.IOSlowAdaptiveClockingFamily",
    "com.apple.iokit.IOStorageFamily",
    "com.apple.iokit.IOSurface",
    "com.apple.iokit.IOTimeSyncFamily",
    "com.apple.iokit.IOUSBDeviceFamily",
    "com.apple.iokit.IOUSBHostFamily",
    "com.apple.iokit.IOUserEthernet",
    "com.apple.kec.Libm",
    "com.apple.kec.corecrypto",
    "com.apple.kec.pthread",
    "com.apple.kernel",
    "com.apple.kext.AppleMatch",
    "com.apple.kext.CoreTrust",
    "com.apple.macos.driver.AppleUSBEthernetHost",
    "com.apple.plugin.IOgPTPPlugin",
    "com.apple.security.AppleImage4",
    "com.apple.security.AppleVPBootPolicy",
    "com.apple.security.Image4",
    "com.apple.security.quarantine",
    "com.apple.security.sandbox",
    "com.x1e.driver.AdrenoProbe",
    "com.x1e.driver.Bluetooth",
    "com.x1e.driver.CpuMetal",
    "com.x1e.driver.EAN",
    "com.x1e.driver.Ethernet",
    "com.x1e.driver.GopDisplay",
    "com.x1e.driver.I2CHID",
    "com.x1e.driver.NVMeBlock",
    "com.x1e.driver.SoftwareAES",
    "com.x1e.driver.UsbXhci",
    "com.x1e.driver.Wifi",
    "com.x1e.driver.WifiProbe",
})

UUID_RE = re.compile(r"^[0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12}$")

GPU_FW_FILES = (
    pathlib.Path("/lib/firmware/qcom/gen70500_gmu.bin"),
    pathlib.Path("/lib/firmware/qcom/gen70500_sqe.fw"),
    pathlib.Path("/lib/firmware/qcom/x1e80100/LENOVO/83ED/qcdxkmsuc8380.mbn"),
)
# The full audio DSP firmware, which el2boot.efi starts before the switch (--usbc).
ADSP_FW_FILES = (
    pathlib.Path("/lib/firmware/qcom/x1e80100/LENOVO/83ED/adsp_dtbs.elf"),
    pathlib.Path("/lib/firmware/qcom/x1e80100/LENOVO/83ED/qcadsp8380.mbn"),
)
# The compute DSP (NPU) firmware of --npu, in the same directory on the ESP. linux-firmware lacks the first; both are on the Windows partition.
CDSP_FW_NAMES = ("cdsp_dtbs.elf", "qccdsp8380.mbn")
WIFI_FW_DIR = pathlib.Path("/lib/firmware/ath12k/WCN7850/hw2.0")
BT_FW_DIR = pathlib.Path("/lib/firmware/qca")


def load_mod(name: str, path: pathlib.Path):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def sha256_file(p: pathlib.Path) -> str:
    h = hashlib.sha256()
    with open(p, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def fetch_tcblaunch(dest: pathlib.Path) -> None:
    """Download tcblaunch.exe 10.0.26100.1 from Microsoft's public symbol server and verify SHA-256."""
    dest.parent.mkdir(parents=True, exist_ok=True)
    print(f"Downloading tcblaunch.exe 10.0.26100.1 from {TCBLAUNCH_MSDL_URL} -> {dest}")
    req = urllib.request.Request(
        TCBLAUNCH_MSDL_URL,
        headers={"User-Agent": "Microsoft-Symbol-Server/10.0.0.0"},
    )
    tmp_path = None
    h = hashlib.sha256()
    total = 0
    try:
        with tempfile.NamedTemporaryFile(dir=dest.parent, prefix=".tcblaunch-", suffix=".tmp", delete=False) as tmp:
            tmp_path = pathlib.Path(tmp.name)
            with urllib.request.urlopen(req, timeout=60) as resp:
                while True:
                    chunk = resp.read(65536)
                    if not chunk:
                        break
                    tmp.write(chunk)
                    h.update(chunk)
                    total += len(chunk)
        digest = h.hexdigest()
        if total != PIN_TCBLAUNCH_SIZE or digest != PIN_TCBLAUNCH_SHA256:
            sys.exit(
                f"ERROR: downloaded tcblaunch failed verification: "
                f"size={total} (want {PIN_TCBLAUNCH_SIZE}), sha256={digest} (want {PIN_TCBLAUNCH_SHA256})"
            )
        tmp_path.replace(dest)
        tmp_path = None
        print(f"Downloaded & verified tcblaunch.exe 10.0.26100.1 ({total} B, sha256={digest})")
    except urllib.error.URLError as exc:
        sys.exit(f"ERROR: failed to download tcblaunch.exe from msdl.microsoft.com: {exc}")
    finally:
        if tmp_path is not None and tmp_path.exists():
            tmp_path.unlink(missing_ok=True)


def verify_pe_efi(p: pathlib.Path) -> None:
    d = p.read_bytes()
    if len(d) < 0x100 or d[:2] != b"MZ":
        sys.exit(f"ERROR: {p} is missing MZ header")
    nt = struct.unpack_from("<I", d, 0x3C)[0]
    if d[nt : nt + 4] != b"PE\x00\x00":
        sys.exit(f"ERROR: {p} is missing PE signature")
    mach = struct.unpack_from("<H", d, nt + 4)[0]
    subsys = struct.unpack_from("<H", d, nt + 24 + 68)[0]
    if mach != 0xAA64 or subsys != 10:
        sys.exit(f"ERROR: {p} unexpected PE Machine={hex(mach)} Subsystem={subsys} (want 0xaa64 / 10)")


def parse_machine_env(path: pathlib.Path) -> dict[str, str]:
    if not path.is_file():
        sys.exit(
            f"ERROR: missing machine env file: {path}\n"
            "Create it first: cp config/machine.env.example config/machine.env && "
            "python3 tools/gen-identity.py && sudo python3 tools/detect-disk-layout.py --write"
        )
    vals: dict[str, str] = {}
    for raw in path.read_text().splitlines():
        line = raw.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        k, v = line.split("=", 1)
        k = k.strip()
        v = v.strip()
        if len(v) >= 2 and v[0] == v[-1] and v[0] in ("'", '"'):
            v = v[1:-1]
        vals[k] = v
    missing = [k for k in REQUIRED_ENV_KEYS if not vals.get(k)]
    if missing:
        sys.exit(f"ERROR: {path} is missing required keys: {', '.join(missing)}")
    for k in ("X1E_ROOT_UUID", "X1E_BOOT_UUID", "X1E_APFS_CONTAINER_UUID"):
        if not UUID_RE.match(vals[k]):
            sys.exit(f"ERROR: {k} in {path} is not a valid UUID: {vals[k]}")
    mac_parts = vals["X1E_MAC_PREFIX"].split(":")
    if len(mac_parts) != 4:
        sys.exit(f"ERROR: X1E_MAC_PREFIX must have 4 colon-separated hex bytes, got: {vals['X1E_MAC_PREFIX']}")
    try:
        mac_bytes = [int(x, 16) for x in mac_parts]
    except ValueError:
        sys.exit(f"ERROR: X1E_MAC_PREFIX contains non-hex byte: {vals['X1E_MAC_PREFIX']}")
    if not (mac_bytes[0] & 0x02) or (mac_bytes[0] & 0x01):
        sys.exit(f"ERROR: X1E_MAC_PREFIX must be locally administered unicast (e.g. 02:xx:xx:xx): {vals['X1E_MAC_PREFIX']}")
    for k in ("X1E_NVME_SAFE_FIRST", "X1E_NVME_SAFE_LAST", "X1E_NVME_LOG_RING_LBA"):
        if not vals[k].isdigit():
            sys.exit(f"ERROR: {k} must be an unsigned decimal LBA, got: {vals[k]}")
    first, last, ring = int(vals["X1E_NVME_SAFE_FIRST"]), int(vals["X1E_NVME_SAFE_LAST"]), int(vals["X1E_NVME_LOG_RING_LBA"])
    if not (0 < first < last and first <= ring <= last):
        sys.exit(f"ERROR: invalid NVMe LBA layout: first={first} ring={ring} last={last}")
    return vals


def format_laa_prefix(mac_prefix: str) -> str:
    return ",".join(f"0x{int(b, 16):02x}" for b in mac_prefix.split(":"))


def toml_escape(s: str) -> str:
    return s.replace("\\", "\\\\").replace('"', '\\"')


def kernel_args_size(line: str) -> int:
    """Bytes the kernel gets: el2boot.efi and DarwinBoot take the paths before " - " away and set no limit of their own."""
    return len(line.partition(" - ")[2].encode("utf-8"))


def menu_args(usbc: bool, camera: bool = False, npu: bool = False) -> str:
    """The el2-v5 line of the menu. --usbc: start the full DSP firmware, and turn on USB-C, displays, USB4 and the
    built-in panel's own identity. Three Bluetooth arguments that only repeat the defaults make room for them."""
    line = EL2_V5_ARGS
    if usbc:
        for default in (" x1e-bt-irq=1", " x1e-bt-vsc-shim=1", " x1e-bt-coex=1"):
            assert line.count(default) == 1, default
            line = line.replace(default, "")
        assert line.startswith("el2boot.efi ")
        line = "el2boot.efi adsp=\\EFI\\UniXNU\\EL2B\\adsp" + line[len("el2boot.efi"):] + " x1e-backlight=1 x1e-ext=2 x1e-usb4=7 x1e-dp-auto=3"
    if npu:
        line = line.replace("el2boot.efi adsp=", "el2boot.efi dsp=", 1)
        assert line.startswith("el2boot.efi dsp=")
    if camera:
        line += " x1e-camera=3"
    size = kernel_args_size(line)
    if not 0 < size <= 1023:
        sys.exit(f"ERROR: el2-v5 kernel boot args must be 1..1023 B, not {size} B")
    return line


def build_usb_menu_text(boot_args: str) -> str:
    tmpl = HERE / "el2-menu-template.toml"
    text = tmpl.read_text()
    cfg = tomllib.loads(text)
    entries = [e for e in cfg.get("entry", []) if e.get("id") == "el2-v5"]
    if len(entries) != 1:
        sys.exit(f"ERROR: expected exactly one 'el2-v5' entry in {tmpl}")
    if entries[0]["args"] != EL2_V5_ARGS:
        sys.exit(f"ERROR: el2-menu-template.toml el2-v5 args drifted from EL2_V5_ARGS")
    text = text.replace(toml_escape(EL2_V5_ARGS), toml_escape(boot_args))
    assert [e["args"] for e in tomllib.loads(text)["entry"] if e.get("id") == "el2-v5"] == [boot_args]
    return text


def merge_live_menu(live_text: str, set_default: bool, boot_args: str) -> str:
    live_cfg = tomllib.loads(live_text)
    if any(e.get("id") == "el2-v5" for e in live_cfg.get("entry", [])):
        sys.exit("ERROR: --live-menu already contains an entry with id='el2-v5'")
    entry_block = (
        '[[entry]]\n'
        'id = "el2-v5"\n'
        'title = "EL2 V5 XNU (M1 30 GiB + 90Hz GPU + Wi-Fi + BT + AWDL)"\n'
        'type = "efi"\n'
        'path = "EL2B/el2boot.efi"\n'
        'dtb = "EL2B/e0a.dtb"\n'
        f'args = "{toml_escape(boot_args)}"\n'
        'enabled = true\n\n'
    )
    first_pos = live_text.find("[[entry]]")
    if first_pos == -1:
        sys.exit("ERROR: --live-menu has no [[entry]] section")
    second_pos = live_text.find("[[entry]]", first_pos + 1)
    insert_at = second_pos if second_pos != -1 else len(live_text)
    prefix = live_text[:insert_at]
    if prefix and not prefix.endswith("\n\n"):
        prefix = prefix.rstrip("\n") + "\n\n"
    merged = prefix + entry_block + live_text[insert_at:]
    if set_default:
        old_def = live_cfg["boot"]["default"]
        target = f'default = "{old_def}"'
        if merged.count(target) != 1:
            sys.exit(f"ERROR: could not uniquely locate {target!r} in --live-menu")
        merged = merged.replace(target, 'default = "el2-v5"', 1)
    merged_cfg = tomllib.loads(merged)
    expected_boot = dict(live_cfg["boot"])
    if set_default:
        expected_boot["default"] = "el2-v5"
    if merged_cfg["boot"] != expected_boot:
        sys.exit("ERROR: merged menu [boot] section changed unexpectedly")
    entries_copy = list(merged_cfg["entry"])
    ins_idx = 1 if second_pos != -1 else len(entries_copy) - 1
    mine = entries_copy.pop(ins_idx)
    if mine.get("id") != "el2-v5" or entries_copy != live_cfg["entry"]:
        sys.exit("ERROR: merged menu altered existing entries")
    return merged


def default_trustcache() -> pathlib.Path | None:
    env_tc = os.environ.get("X1E_TRUSTCACHE")
    candidates = []
    if env_tc:
        candidates.append(pathlib.Path(env_tc))
    candidates.extend([
        ROOT / "build/xnu-x1e/26C60/efi/kc-x1e.macho.trustcache",
        ROOT / "build/k8k9-stage/kc-xnu-k8k9.macho.trustcache",
    ])
    for c in candidates:
        if c.is_file() and c.stat().st_size > 0:
            return c
    return None


def check_firmware_hint(p: pathlib.Path) -> str:
    if p.is_file():
        return "OK"
    zst = pathlib.Path(str(p) + ".zst")
    if zst.is_file():
        return f"MISSING (compressed {zst} exists; run: sudo zstd -d {zst})"
    return "MISSING"


def link_kernel(v4_dir: pathlib.Path, out_dir: pathlib.Path, dvm_dir: pathlib.Path, apple_kc: pathlib.Path):
    work = v4_dir / "build/xnu-x1e/26C60"
    seg = out_dir / "el2-v5-segaddrs.sh"
    image = out_dir / "kernel-el2-v5.macho"
    seed = out_dir / "kernel-seed.macho"

    obj_root = work / "obj"
    if obj_root.is_dir():
        print(f"Clearing obj tree for clean 26C60 link (0051 BCM2837.h config): {obj_root}")
        shutil.rmtree(obj_root)

    base_env = os.environ | {
        "DVM_DIR": str(dvm_dir),
        "X1E_KC_PROFILE": "26C60",
        "XNU_NATIVE_TRUST_CACHE": "1",
    }

    print("==> [1/5] Linking seed 26C60 kernel (no historical kernel required)...")
    with open(out_dir / "link-seed.log", "w") as log:
        sp.run(
            ["bash", str(v4_dir / "tools/stage1-kernel/build-xnu-x1e.sh")],
            check=True,
            env=base_env | {"KERNEL_OUT": str(seed)},
            stdout=log,
            stderr=sp.STDOUT,
        )

    def run_layout(kern_path: pathlib.Path) -> None:
        sp.run(
            [sys.executable, str(ROOT / "tools/stage1-kc/kc_layout_x1e.py"), str(dvm_dir), str(apple_kc), str(kern_path), "--write", str(seg)],
            check=True,
            stdout=sp.PIPE,
            text=True,
        )
        # The layout tool leaves 64 KiB behind __TEXT_EXEC and does not know EXTRA_KEEP;
        # com.apple.kext.triggers ends 0x6c4 bytes past the start it picks. Use half of the spare room.
        if EXTRA_KEEP:
            t = seg.read_text(); m = re.search(r"a __TEXT_EXEC (0x[0-9a-f]+);", t)
            seg.write_text(t.replace(m.group(0), f"a __TEXT_EXEC {int(m.group(1), 16) + 0x8000:#x};"))

    run_layout(seed)
    for attempt in range(4):
        before = seg.read_bytes()
        segaddrs_val = sp.run(["bash", str(seg)], check=True, stdout=sp.PIPE, text=True).stdout
        print(f"==> [2/5] Converging kernel segment addresses (attempt {attempt + 1}/4)...")
        with open(out_dir / f"link-conv-{attempt}.log", "w") as log:
            sp.run(
                ["bash", str(v4_dir / "tools/stage1-kernel/build-xnu-x1e.sh")],
                check=True,
                env=base_env | {"XNU_KC_SEGADDRS": segaddrs_val, "KERNEL_OUT": str(image)},
                stdout=log,
                stderr=sp.STDOUT,
            )
        run_layout(image)
        if seg.read_bytes() == before:
            print(f"Kernel segment addresses converged on attempt {attempt + 1} -> {image}")
            return image, seg.with_suffix(".json")
    sys.exit("ERROR: kernel segment addresses did not converge in 4 attempts")


def check_usbc_gop_obj(obj_path) -> None:
    """The full display driver under the EL2 monitor: no watchdog frames, no secure monitor calls, and the features are there."""
    text = sp.check_output(["llvm-objdump", "-d", "--no-show-raw-insn", str(obj_path)], text=True)
    calls = [line for line in text.splitlines() if re.search(r"\t(smc|hvc)\b", line)]
    if calls:
        sys.exit(f"USB-C VIOLATION: {len(calls)} secure monitor or hypervisor calls in {obj_path}:\n" + "\n".join(calls[:5]))
    names = sp.check_output(["llvm-nm", "--demangle", str(obj_path)], text=True)
    for bad in ("x1eGwdtMapLocked", "x1eSetHardwareWatchdogLocked"):
        if bad in names:
            sys.exit(f"USB-C VIOLATION: forbidden symbol {bad!r} in {obj_path}")
    strings = sp.check_output(["strings", str(obj_path)], text=True)
    for need in ("X1EBattery: boot-init", "X1EUsbRoute: port", "X1EAdspLink", "idle sleep blocked (assertion",
                 "firmware started without TrustZone"):
        if need not in strings:
            sys.exit(f"USB-C: {need!r} is missing from {obj_path}")
    print("USB-C display driver OK (no secure monitor calls, no watchdog frames)")


def compile_camera(compile_obj, nroot: pathlib.Path, tree: pathlib.Path, linux: pathlib.Path) -> pathlib.Path:
    """The front camera. Its register tables are generated from a Linux tree, as tools/stage1-kc/build-kc-x1e.sh does."""
    camera_dir = tree / "tools/stage1-kc/native-camera"
    disp_inc = tree / "tools/stage1-kc/native-display"
    d = nroot / "X1ECamera"
    d.mkdir(parents=True, exist_ok=True)
    for script, source, table in (
        ("gen-ov02c10-regs.py", "drivers/media/i2c/ov02c10.c", "X1ECameraOv02c10Regs.h"),
        ("gen-csiphy-x1e-lanes.py", "drivers/media/platform/qcom/camss/camss-csiphy-3ph-1-0.c", "X1ECameraCsiphyLanes.h"),
    ):
        sp.run([sys.executable, str(camera_dir / script), str(linux / source), str(d / table)], check=True)
    flags = [f"-I{d}", f"-I{camera_dir}", f"-I{disp_inc}"]
    compile_obj(disp_inc / "QcomRpmh.c", d / "QcomRpmh.o", extra_flags=flags, is_c=True)
    compile_obj(camera_dir / "X1ECamera.cpp", d / "X1ECamera.o", extra_flags=flags)
    (d / "objects.json").write_text(json.dumps([str(d / "QcomRpmh.o"), str(d / "X1ECamera.o")], indent=2) + "\n")
    manifest = d / "X1ECamera.json"
    manifest.write_text(json.dumps({
        "name": "X1ECamera",
        "bundle": "com.x1e.driver.Camera",
        "version": "1.0.0",
        "objects": str(d / "objects.json"),
        "start": "_x1e_camera_start",
        "stop": "_x1e_camera_stop",
        "libraries": {f"com.apple.kpi.{k}": "18.0.0" for k in ("iokit", "libkern", "mach", "bsd", "private", "unsupported")},
        "personalities": {
            "X1ECamera": {
                "CFBundleIdentifier": "com.x1e.driver.Camera",
                "IOClass": "X1ECamera",
                "IOProviderClass": "IOResources",
                "IOResourceMatch": "IOKit",
                "IOMatchCategory": "X1ECamera",
            }
        },
    }, indent=2) + "\n")
    return manifest


def compile_npu(compile_obj, nroot: pathlib.Path, tree: pathlib.Path) -> pathlib.Path:
    """The compute DSP that el2boot starts before the switch: message channel, user processes and their memory.
    ANEDriver and H11ANEIn stand in for Apple's Neural Engine. The system sees them once a process runs on the DSP."""
    cdsp_dir = tree / "tools/stage1-kc/native-cdsp"
    disp_inc = tree / "tools/stage1-kc/native-display"
    d = nroot / "X1ECdspNpu"
    d.mkdir(parents=True, exist_ok=True)
    flags = [f"-I{cdsp_dir}", f"-I{disp_inc}", "-DX1E_EL2_NO_PAS=1"]
    objs = []
    for src in (cdsp_dir / "X1ECdspCore.c", *(disp_inc / f"{n}.c" for n in
                ("X1EFastRpcCore", "QcomGlink", "QcomRpmh", "QcomSmem", "QcomSmp2p", "X1EAdspFw"))):
        compile_obj(src, d / f"{src.stem}.o", extra_flags=flags, is_c=True)
        objs.append(str(d / f"{src.stem}.o"))
    compile_obj(cdsp_dir / "X1ECdspService.cpp", d / "X1ECdspService.o", extra_flags=flags)
    objs.append(str(d / "X1ECdspService.o"))
    for obj in objs:
        text = sp.check_output(["llvm-objdump", "-d", "--no-show-raw-insn", obj], text=True)
        if re.search(r"\t(smc|hvc)\b", text):
            sys.exit(f"NPU VIOLATION: secure monitor or hypervisor call in {obj}")
    (d / "objects.json").write_text(json.dumps(objs, indent=2) + "\n")
    manifest = d / "X1ECdspNpu.json"
    manifest.write_text(json.dumps({
        "name": "X1ECdspNpu",
        "bundle": "com.x1e.driver.CdspNpu",
        "version": "1.0.0",
        "objects": str(d / "objects.json"),
        "start": "_x1e_cdsp_start",
        "stop": "_x1e_cdsp_stop",
        "libraries": {"com.apple.iokit.IOSurface": "1.0"} |
                     {f"com.apple.kpi.{k}": "18.0.0" for k in ("iokit", "libkern", "mach", "bsd", "private", "unsupported")},
        "personalities": {
            "X1ECdspNpu": {
                "CFBundleIdentifier": "com.x1e.driver.CdspNpu",
                "IOClass": "X1ECdspNpu",
                "IOProviderClass": "IOResources",
                "IOResourceMatch": "IOKit",
                "IOMatchCategory": "X1ECdspNpu",
                "IOUserClientClass": "X1ECdspUserClient",
            },
            **{name: {
                "CFBundleIdentifier": "com.x1e.driver.CdspNpu",
                "IOClass": name,
                "IOProviderClass": "IOResources",
                "IOResourceMatch": "IOKit",
                "IOMatchCategory": name,
                "IOUserClientClass": "H11ANEInUserClient",
            } for name in ("H11ANEIn", "ANEDriver")},
        },
    }, indent=2) + "\n")
    return manifest


def compile_usb4(compile_obj, nroot: pathlib.Path, tree: pathlib.Path, work: pathlib.Path) -> pathlib.Path:
    kdir = tree / "tools/stage1-kc"
    usb4_dir = kdir / "native-usb4"
    disp_inc = kdir / "native-display"
    net_inc = work / "inc-net"
    d = nroot / "X1EUsb4"
    d.mkdir(parents=True, exist_ok=True)
    rpmh_o = d / "QcomRpmh.o"
    svc_o = d / "X1EUsb4.o"
    flags = [
        f"-I{usb4_dir}", f"-I{disp_inc}", f"-I{net_inc}",
        "-DX1E_USB4_HANDOFF=1", "-DX1E_USB4_FW_CHECK=1",
        "-DX1E_USB4_ID_CHECK=1", "-DX1E_USB4_COLD_CHECK=1",
        "-DX1E_USB4_R1=1", "-DX1E_EL2_NO_GWDT=1",
    ]
    compile_obj(disp_inc / "QcomRpmh.c", rpmh_o, extra_flags=[f"-I{usb4_dir}", f"-I{disp_inc}"], is_c=True)
    compile_obj(usb4_dir / "X1EUsb4.cpp", svc_o, extra_flags=flags)
    objs = [str(rpmh_o), str(svc_o)]
    (d / "objects.json").write_text(json.dumps(objs, indent=2) + "\n")
    manifest = {
        "name": "X1EUsb4",
        "bundle": "com.x1e.driver.Usb4",
        "version": "1.0.0",
        "objects": str(d / "objects.json"),
        "start": "_x1e_usb4_start",
        "stop": "_x1e_usb4_stop",
        "libraries": {
            "com.apple.kpi.iokit": "18.0.0",
            "com.apple.kpi.libkern": "18.0.0",
            "com.apple.kpi.mach": "18.0.0",
            "com.apple.kpi.bsd": "18.0.0",
            "com.apple.kpi.private": "18.0.0",
            "com.apple.kpi.unsupported": "18.0.0",
            "com.apple.iokit.IONetworkingFamily": "1.0.0b1",
            "com.apple.iokit.IOStorageFamily": "1.0.0",
        },
        "personalities": {
            "X1EUsb4": {
                "CFBundleIdentifier": "com.x1e.driver.Usb4",
                "IOClass": "X1EUsb4",
                "IOProviderClass": "IOResources",
                "IOResourceMatch": "IOKit",
                "IOMatchCategory": "X1EUsb4",
            },
            "X1EUsb4UsbHoldASM246x": {
                "CFBundleIdentifier": "com.x1e.driver.Usb4",
                "IOClass": "X1EUsb4UsbHold",
                "IOProviderClass": "IOUSBHostInterface",
                "idVendor": 0x174C,
                "idProduct": 0x2463,
                "bInterfaceNumber": 0,
                "bConfigurationValue": 1,
                "IOProbeScore": 100000,
            },
        },
        "vtable": [
            {"class": "X1EUsb4Net", "base": "IOEthernetController",
             "base_kext": "com.apple.iokit.IONetworkingFamily", "slots": 400, "ignore_slots": [16]},
            {"class": "X1EUsb4NvmeBlock", "base": "IOBlockStorageDevice",
             "base_kext": "com.apple.iokit.IOStorageFamily", "slots": 150, "ignore_slots": [16]},
        ],
    }
    mp = d / "X1EUsb4.json"
    mp.write_text(json.dumps(manifest, indent=2) + "\n")
    return mp


def main() -> None:
    ap = argparse.ArgumentParser(description="Clean standalone EL2 V5 kernel collection & stage builder.")
    ap.add_argument("--v4-dir", type=pathlib.Path, default=ROOT / "build/xnu-v4", help="Reconstructed xnu-v4 tree (default: build/xnu-v4)")
    ap.add_argument("--machine-env", type=pathlib.Path, default=pathlib.Path(os.environ.get("X1E_MACHINE_ENV", ROOT / "config/machine.env")))
    ap.add_argument("--dvm-dir", type=pathlib.Path, default=pathlib.Path(os.environ.get("DVM_DIR", pathlib.Path.home() / "Documents/Github/xnulinux-dvm")))
    ap.add_argument("--apple-kc", type=pathlib.Path, default=ROOT / "build/26C60/kc-26C60-vma2.bin")
    ap.add_argument("--trustcache", type=pathlib.Path, default=None, help="26C60 trustcache path (auto-detected if omitted)")
    ap.add_argument("--efi", type=pathlib.Path, default=ROOT / "build/el2-orb-awdl/darwinboot-el2-m1-p7b.efi")
    ap.add_argument("--el2boot", type=pathlib.Path, default=ROOT / "build/el2-linux/el2boot.efi")
    ap.add_argument("--dtb", type=pathlib.Path, default=ROOT / "build/el2-e0a/e0a.dtb")
    ap.add_argument("--tcblaunch", type=pathlib.Path, default=None, help="Path to Microsoft tcblaunch.exe 26100.1 (default: build/tcblaunch-1.exe if present)")
    ap.add_argument("--fetch-tcblaunch", action="store_true", help="Download tcblaunch.exe 26100.1 from Microsoft public symbol server (msdl.microsoft.com) and verify SHA-256")
    ap.add_argument("--allow-other-tcblaunch", action="store_true", help="Allow tcblaunch.exe with a different SHA-256 (prints warning)")
    ap.add_argument("--live-menu", type=pathlib.Path, default=None, help="Optional existing unixnu.toml to merge el2-v5 into -> stage/el2.toml")
    ap.add_argument("--set-default", action="store_true", help="With --live-menu, set default='el2-v5' in stage/el2.toml")
    ap.add_argument("--readonly-nvme", action="store_true", help="Compile X1ENVMeBlock with -DX1E_NVME_READONLY=1")
    ap.add_argument("--camera-linux", type=pathlib.Path, metavar="DIR",
                    help="add the front camera (OV02C10); DIR is a Linux source tree, read for its register tables, see tools/stage1-kc/native-camera")
    ap.add_argument("--npu", type=pathlib.Path, metavar="DIR",
                    help=f"add the compute DSP (NPU); DIR holds its firmware, {' and '.join(CDSP_FW_NAMES)}, from the machine's own Windows")
    ap.add_argument("--usbc", action="store_true",
                    help="Full display driver (USB-C orientation, external displays, battery), USB4 and sound; needs a tree made with USBC=1 and build/usb4/x1e-usb4-uc.bin")
    ap.add_argument("--out-dir", type=pathlib.Path, default=ROOT / "build/el2-v5-clean")
    ap.add_argument("--check", action="store_true", help="Validate machine.env, menus, and prerequisites without compiling")
    ap.add_argument("--strict", action="store_true", help="With --check, exit non-zero if any prerequisite is missing")
    args = ap.parse_args()

    v4_dir = args.v4_dir.resolve()
    out_dir = args.out_dir.resolve()
    stage = out_dir / "stage"
    dvm_dir = args.dvm_dir.resolve()
    apple_kc = args.apple_kc.resolve()
    tc_path = args.trustcache.resolve() if args.trustcache else default_trustcache()
    tcb_candidate = args.tcblaunch.resolve() if args.tcblaunch else (ROOT / "build/tcblaunch-1.exe")
    if args.fetch_tcblaunch and not tcb_candidate.is_file():
        fetch_tcblaunch(tcb_candidate)
    tcb_path = tcb_candidate if tcb_candidate.is_file() else None

    env_vals = parse_machine_env(args.machine_env.resolve())
    laa_prefix = format_laa_prefix(env_vals["X1E_MAC_PREFIX"])
    if args.camera_linux and not args.usbc:
        sys.exit("ERROR: --camera-linux needs --usbc: the change for a system without Gunyah is part of that tree")
    if args.npu and not args.usbc:
        sys.exit("ERROR: --npu needs --usbc: el2boot starts both DSPs, and the changes for a system without Gunyah are part of that tree")
    cdsp_fw = [args.npu.resolve() / n for n in CDSP_FW_NAMES] if args.npu else []
    boot_args = menu_args(args.usbc, args.camera_linux is not None, args.npu is not None)
    usb_menu_text = build_usb_menu_text(boot_args)
    merged_menu_text = None
    if args.live_menu is not None:
        if not args.live_menu.is_file():
            sys.exit(f"ERROR: --live-menu not found: {args.live_menu}")
        merged_menu_text = merge_live_menu(args.live_menu.read_text(), args.set_default, boot_args)

    if (v4_dir / "tools/stage1-kc/native-display/X1EUsbRoute.h").is_file() != args.usbc and (v4_dir / "tools").is_dir():
        sys.exit("ERROR: --usbc needs a tree made with USBC=1 bash tools/stage0-el2/prepare_v4_tree.sh, and a build without it needs one made without")

    print(f"Machine env OK: {args.machine_env} (X1E_MAC_PREFIX={env_vals['X1E_MAC_PREFIX']} -> {laa_prefix}, readonly_nvme={args.readonly_nvme})")
    print(f"Boot args OK: {kernel_args_size(boot_args)} B for the kernel (<= 1023 B)")

    # Prerequisite audit
    net_hdrs = ROOT / "build/IONetworkingFamily-188/IOEthernetController.h"
    ath_objs_json = ROOT / "build/ath12k/obj/objects.json"
    xhci_abi_py = ROOT / "refs/lenzhang_UniXNU-xiaomipad8pro/tooling/k27/xhci-abi.py"
    xhci_abi_json = ROOT / "refs/lenzhang_UniXNU-xiaomipad8pro/data/usb-xhci/abi-26C5035r-mac17j.json"
    existing_usb_abi = ROOT / "build/xnu-x1e/26C60/native-kexts/X1EUsbXhci/OriginalUsbXhciABI.h"

    checks = [
        ("v4 tree", (v4_dir / "build/xnu-x1e/xnu/osfmk").is_dir(), "bash tools/stage0-el2/prepare_v4_tree.sh"),
        ("macOS-DroidVM", (dvm_dir / "scripts/kc-build.py").is_file(), "set --dvm-dir or DVM_DIR"),
        ("26C60 Apple KC", apple_kc.is_file(), "build/26C60/kc-26C60-vma2.bin (from macOS 27.3 26C60 IPSW)"),
        ("26C60 trustcache", bool(tc_path and tc_path.is_file()), "python3 tools/build-trustcache.py --ipsw <26C60 IPSW> --out <path>"),
        ("darwinboot-el2-m1-p7b.efi", args.efi.is_file(), "bash tools/stage0-el2/build-efi-m1-p7b.sh"),
        ("el2boot.efi", args.el2boot.is_file(), "bash tools/stage0-el2/switch/build_el2boot.sh"),
        ("e0a.dtb", args.dtb.is_file(), "bash tools/stage0-el2/dtb/build_e0a_dtb.sh"),
        ("tcblaunch.exe 26100.1", bool(tcb_path and tcb_path.is_file()), "pass --tcblaunch /path/to/tcblaunch-1.exe or --fetch-tcblaunch"),
        ("IONetworkingFamily-188", net_hdrs.is_file(), "git clone --depth 1 --branch IONetworkingFamily-188 https://github.com/apple-oss-distributions/IONetworkingFamily.git build/IONetworkingFamily-188"),
        ("USB xHCI ABI source", existing_usb_abi.is_file() or (xhci_abi_py.is_file() and xhci_abi_json.is_file()), "bash tools/fetch-refs.sh"),
        ("Ath12kWifi objects", ath_objs_json.is_file(), "auto-built via: python3 -I tools/stage5-wifi/build-ath12k-objs.py"),
        ("Wi-Fi firmware dir", WIFI_FW_DIR.is_dir(), f"install WCN7850 firmware under {WIFI_FW_DIR}"),
        ("BT firmware dir", BT_FW_DIR.is_dir(), f"install QCA BT firmware under {BT_FW_DIR}"),
    ]
    if args.usbc:
        checks.append(("USB4 microcode", (ROOT / "build/usb4/x1e-usb4-uc.bin").is_file(), "tools/usb4/extract-uc-fw.sh <read-only Windows>/Windows/System32/drivers/QcUsb4Filter8380.sys"))
        checks += [(f"ADSP fw {fw.name}", fw.is_file(), check_firmware_hint(fw)) for fw in ADSP_FW_FILES]
    checks += [(f"CDSP fw {fw.name}", fw.is_file(), "from the machine's own Windows, see docs/el2-v5/reproducing-from-scratch.md") for fw in cdsp_fw]
    for fw in GPU_FW_FILES:
        checks.append((f"GPU fw {fw.name}", fw.is_file(), check_firmware_hint(fw)))

    missing_items = []
    for label, ok, hint in checks:
        status = "OK" if ok else "MISSING"
        print(f"  [{status:7s}] {label}" + ("" if ok else f"  -> {hint}"))
        if not ok:
            missing_items.append(label)

    if args.check:
        stage.mkdir(parents=True, exist_ok=True)
        (stage / "unixnu-usb.toml").write_text(usb_menu_text)
        print(f"Wrote USB menu template -> {stage / 'unixnu-usb.toml'}")
        if merged_menu_text is not None:
            (stage / "el2.toml").write_text(merged_menu_text)
            print(f"Wrote merged menu -> {stage / 'el2.toml'}")
        if args.strict and missing_items:
            sys.exit(f"ERROR: missing prerequisites: {', '.join(missing_items)}")
        print("Check complete (no build executed).")
        return

    # Full build mode: enforce all required inputs
    if not (tcb_path and tcb_path.is_file()):
        sys.exit("ERROR: missing tcblaunch.exe 26100.1 (pass --tcblaunch /path/to/tcblaunch-1.exe or --fetch-tcblaunch)")
    tcb_sha = sha256_file(tcb_path)
    if tcb_sha != PIN_TCBLAUNCH_SHA256:
        if not args.allow_other_tcblaunch:
            sys.exit(
                f"ERROR: tcblaunch SHA-256 mismatch: got {tcb_sha}, want {PIN_TCBLAUNCH_SHA256} (26100.1).\n"
                "Newer tcblaunch builds are known to fail Secure Launch. Pass --allow-other-tcblaunch to override."
            )
        print(f"WARNING: using unverified tcblaunch SHA-256 {tcb_sha} (expected {PIN_TCBLAUNCH_SHA256})")

    if not apple_kc.is_file():
        sys.exit(f"ERROR: missing 26C60 Apple KC: {apple_kc}")
    apple_sha = sha256_file(apple_kc)
    if apple_sha != PIN_APPLE_KC_SHA256:
        sys.exit(f"ERROR: 26C60 Apple KC SHA-256 mismatch: got {apple_sha}, want {PIN_APPLE_KC_SHA256}")

    if not (tc_path and tc_path.is_file()):
        sys.exit("ERROR: missing 26C60 trustcache (pass --trustcache or run tools/build-trustcache.py)")
    for label, path in (("darwinboot-el2-m1-p7b.efi", args.efi), ("el2boot.efi", args.el2boot), ("e0a.dtb", args.dtb)):
        if not path.is_file():
            sys.exit(f"ERROR: missing {label}: {path}")
    verify_pe_efi(args.efi)
    verify_pe_efi(args.el2boot)

    if not (v4_dir / "build/xnu-x1e/xnu/osfmk").is_dir():
        sys.exit(f"ERROR: missing reconstructed v4 tree at {v4_dir}; run bash tools/stage0-el2/prepare_v4_tree.sh")
    if not net_hdrs.is_file():
        sys.exit(
            f"ERROR: missing {net_hdrs}\n"
            "Run: git clone --depth 1 --branch IONetworkingFamily-188 "
            "https://github.com/apple-oss-distributions/IONetworkingFamily.git build/IONetworkingFamily-188"
        )
    for fw in GPU_FW_FILES:
        if not fw.is_file():
            sys.exit(f"ERROR: missing GPU firmware {fw}: {check_firmware_hint(fw)}")
    if not WIFI_FW_DIR.is_dir() or not BT_FW_DIR.is_dir():
        sys.exit(f"ERROR: missing Wi-Fi ({WIFI_FW_DIR}) or BT ({BT_FW_DIR}) firmware directory")

    out_dir.mkdir(parents=True, exist_ok=True)

    # Always a full build of the Ath12kWifi objects (seconds): --incremental-awdl only checks a few files, so an edit to
    # nw_awdl_proto.c or a shared header would leave old objects in the kernel collection.
    print("==> Building Ath12kWifi objects (GPL-2.0 independent component)...")
    sp.run([sys.executable, "-I", str(ROOT / "tools/stage5-wifi/build-ath12k-objs.py")], check=True)

    # Ensure OriginalUsbXhciABI.h is available (auto-generate into out_dir/abi if missing)
    usb_abi_src = existing_usb_abi
    if not usb_abi_src.is_file():
        if not (xhci_abi_py.is_file() and xhci_abi_json.is_file()):
            sys.exit("ERROR: missing OriginalUsbXhciABI.h and refs/lenzhang_UniXNU-xiaomipad8pro generator")
        abi_dir = out_dir / "abi"
        abi_dir.mkdir(parents=True, exist_ok=True)
        print(f"==> Generating OriginalUsbXhciABI.h into {abi_dir}...")
        sp.run([sys.executable, str(xhci_abi_py), "header", "--abi", str(xhci_abi_json), "--out", str(abi_dir)], check=True)
        usb_abi_src = abi_dir / "OriginalUsbXhciABI.h"

    # Link clean 26C60 EL2 kernel and converge segment addresses
    image, seg = link_kernel(v4_dir, out_dir, dvm_dir, apple_kc)

    nm_out = sp.check_output(["llvm-nm", str(image)], text=True)
    for sym in ("ml_timebase_fast_trap", "x1e_range_tlbi_available", "x1e_mmap_large_align",
                "_sysctl__kern_hv_support", "_nullfs_vfsops"):
        if sym not in nm_out:
            sys.exit(f"ERROR: missing required kernel symbol in {image}: {sym}")

    # Load helper modules and override paths cleanly
    p3 = load_mod("build_p3_kc", HERE / "build_p3_kc.py")
    p4 = load_mod("build_p4_kc", HERE / "build_p4_kc.py")
    g1 = load_mod("build_g1_kc", HERE / "build_g1_kc.py")
    w1 = load_mod("build_wifi_kc", HERE / "build_wifi_kc.py")
    bt = load_mod("build_bt_kc", HERE / "build_bt_kc.py")
    r2 = load_mod("build_v5_ios_mirror_r2_kc", HERE / "build_v5_ios_mirror_r2_kc.py")

    work = v4_dir / "build/xnu-x1e/26C60"
    for mod in (p3, p4, g1.p4, w1.p4, bt.p4):
        mod.TREE = v4_dir
        mod.WORK = work
        mod.DVM = dvm_dir
        mod.APPLE = apple_kc
        mod.SDK_KERN_INC = dvm_dir / "toolchains/sdks/MacOSX26.1.sdk/System/Library/Frameworks/Kernel.framework/Headers"

    nvme_defines = [
        f"-DX1E_NVME_SAFE_FIRST={env_vals['X1E_NVME_SAFE_FIRST']}ULL",
        f"-DX1E_NVME_SAFE_LAST={env_vals['X1E_NVME_SAFE_LAST']}ULL",
        f"-DX1E_NVME_LOG_RING_LBA={env_vals['X1E_NVME_LOG_RING_LBA']}ULL",
        f'-DX1E_APFS_CONTAINER_UUID="{env_vals["X1E_APFS_CONTAINER_UUID"]}"',
    ]
    if args.readonly_nvme:
        nvme_defines.append("-DX1E_NVME_READONLY=1")

    p4.OUT = out_dir
    p4.NVME_DEFINES = nvme_defines
    p4.USB_ABI_SRC = usb_abi_src
    p4.KEEP = [
        *p4.KEEP,
        "com.apple.iokit.IOBluetoothFamily",
        "com.apple.IOTextEncryptionFamily",
        "com.apple.security.AppleVPBootPolicy",
        *EXTRA_KEEP,
    ]
    p4.GOP_EXTRA_DEFINES = ["-DX1E_V4_ALLOW_DPU=1", "-DX1E_V4_ALLOW_PERF=1"]
    if args.usbc:
        p4.GOP_EXTRA_DEFINES += ["-DX1E_EL2_NO_GWDT=1", "-DX1E_EL2_NO_PAS=1",
                                 "-DX1E_EL2_DEFAULTS=1", "-DX1E_USB4_HANDOFF=1"]
        p4.check_p4_gop_obj = check_usbc_gop_obj
    base_compile = p4.make_compiler()

    def compile_obj(src, dst, *c_args, extra_flags=(), **c_kwargs):
        ef = []
        src_name = pathlib.Path(src).name
        for flag in extra_flags:
            if src_name == "X1EEthernet.cpp" and flag.startswith("-DX1E_LAA_PREFIX="):
                ef.append(f"-DX1E_LAA_PREFIX={laa_prefix}")
            else:
                ef.append(flag)
        if args.usbc and src_name == "X1EGopDisplay.cpp":
            ef.remove("-DX1E_V4_MINIMAL_GOP=1")
        if src_name == "X1EEAN.cpp":
            ef.append("-DX1E_PUBLISH_IONVRAM=1")
        return base_compile(src, dst, *c_args, extra_flags=ef, **c_kwargs)

    print("==> [3/5] Compiling native kexts (including GPU, Wi-Fi, BT, AWDL, IONVRAM)...")
    manifests = p4.compile_natives(compile_obj)
    manifests.append(g1.compile_adreno_probe(compile_obj, out_dir / "native"))
    manifests.extend(w1.compile_wifi_kexts(compile_obj, out_dir / "native"))
    manifests.append(bt.compile_bluetooth_kext(compile_obj, out_dir / "native"))

    if args.usbc:
        manifests.append(compile_usb4(compile_obj, out_dir / "native", v4_dir, work))
    if args.camera_linux:
        manifests.append(compile_camera(compile_obj, out_dir / "native", v4_dir, args.camera_linux.resolve()))

    if args.npu:
        manifests.append(compile_npu(compile_obj, out_dir / "native", v4_dir))

    ean_strs = sp.check_output(["strings", str(out_dir / "native/X1EEAN/X1EEAN.o")], text=True)
    assert "published IONVRAM resource" in ean_strs, "X1EEAN missing IONVRAM publish!"
    gop_strs = sp.check_output(["strings", str(out_dir / "native/X1EGopDisplay/X1EGopDisplay.o")], text=True)
    assert "DPU beam sync on" in gop_strs and "G4b Plan-A CB" in gop_strs and ("V4 perf GOP mode active" in gop_strs) != args.usbc
    if args.usbc:
        gop_undef = sp.check_output(["llvm-nm", "-u", str(out_dir / "native/X1EGopDisplay/X1EGopDisplay.o")], text=True)
        assert "x1e_sleep_enabled" in gop_undef, "X1EGopDisplay does not ask the kernel whether sleep is on!"
    assert "slowmax=%u gaveup=%llu" in gop_strs, "PR 137 strings missing from X1EGopDisplay.o!"
    # A driver class that is compiled but not registered never starts, and nothing else reports it.
    gop_classes = {p["IOClass"] for p in json.loads((out_dir / "native/X1EGopDisplay/X1EGopDisplay.json").read_text())["personalities"].values()}
    assert "X1EAmbientLightService" in gop_classes, "the light sensor's HID service is not registered!"
    for bad in (() if args.usbc else ("x1e_hw_wdog",)) + ("[X1E-HW-WDOG]", "auto-disarming x1e_boot_wdog"):
        assert bad not in gop_strs, f"GOP VIOLATION: forbidden string {bad!r}!"
    svc_strs = sp.check_output(["strings", str(out_dir / "native/X1EAdrenoProbe/X1EAdrenoService.o")], text=True)
    assert "X1EGpuManifestTooMany" in svc_strs and "X1EGpuManifestUnresolved" in svc_strs, "PR 145 strings missing!"

    print("==> [4/5] Building the EL2 V5 kernel collection, .gpuaddon, and .adt...")
    kc_out = out_dir / "kc-el2-v5.macho"
    p4.build_kc(image, seg, manifests, kc_out)
    sp.run([sys.executable, str(ROOT / "tools/stage0-el2/check_kc_overlap.py"), str(kc_out)], check=True)
    have = set(p4.members(kc_out.read_bytes()))
    optional = {"com.x1e.driver.Usb4"} if args.usbc else set()
    if args.camera_linux:
        optional |= {"com.x1e.driver.Camera"}
    if args.npu:
        optional |= {"com.x1e.driver.CdspNpu"}
    expected = EXPECTED_89_MEMBERS | optional
    if have != expected:
        sys.exit(
            f"ERROR: KC member mismatch ({len(have)} vs expected {len(expected)}):\n"
            f"  +{sorted(have - expected)}\n"
            f"  -{sorted(expected - have)}"
        )
    got_native = {x for x in have if x.startswith("com.x1e.")}
    assert got_native == bt.ALLOWED_NATIVE | optional, f"native kext mismatch: {sorted(got_native)}"
    bad = [x for x in have if x not in p4.ALLOWED_APPLE_DEP_LIBS and x not in EXTRA_KEEP and x not in optional and any(s in x for s in bt.FORBIDDEN_MEMBER_SUBSTRINGS)]
    assert not bad, f"FORBIDDEN hardware kexts in KC: {bad}"

    shutil.copyfile(tc_path, f"{kc_out}.trustcache")

    addon_path = pathlib.Path(f"{kc_out}.gpuaddon")
    join_file = ROOT / "build/stage5-wifi/join.txt"
    sp.run([
        sys.executable, "-I", str(ROOT / "tools/stage5-wifi/make-wifi-addon.py"),
        "--fw-dir", str(WIFI_FW_DIR),
        "--bt-fw-dir", str(BT_FW_DIR),
        "--bundle", "/nonexistent",
        "--join", str(join_file) if join_file.is_file() else "/nonexistent",
        *(["--usb4-uc"] if args.usbc else []),
        str(addon_path),
    ], check=True)
    raw = addon_path.read_bytes()
    magic, tag, _cnt, tot = struct.unpack_from("<8s4sIQ", raw, 0)
    assert magic == b"NGPUADD2" and tag == b"X1EW" and tot == len(raw)

    adt_path = pathlib.Path(f"{kc_out}.adt")
    adt_env = os.environ | {"X1E_MACHINE_ENV": str(args.machine_env.resolve())}
    if args.npu:
        adt_env["X1E_KC_PROFILE"] = "26C60"     # adds the "ane" node: Apple's compiler takes the engine's type from it
    sp.run([
        sys.executable, str(ROOT / "tools/stage1-kernel/build_x1e_adt.py"),
        "--for-kc", "--no-ramdisk", "--addon", "--window-gib", "8",
        "--lp-sip0", "0x802", "--identity", "Mac17,11",
        "--output", str(adt_path),
    ], check=True, env=adt_env)
    r2.patch_adt_chosen(adt_path, [
        ("secureboot-certificate-format", b"x509\x00"),
        ("secureboot-key-scheme", b"rsa4096\x00"),
    ])

    print(f"==> [5/5] Assembling stage directory -> {stage}")
    if stage.exists():
        shutil.rmtree(stage)
    stage.mkdir(parents=True)

    shutil.copyfile(args.el2boot, stage / "el2boot.efi")
    shutil.copyfile(tcb_path, stage / "tcblaunch-1.exe")
    shutil.copyfile(args.dtb, stage / "e0a.dtb")
    shutil.copyfile(args.efi, stage / "darwinboot-el2.efi")
    shutil.copyfile(kc_out, stage / "xnu-el2.macho")
    shutil.copyfile(adt_path, stage / "xnu-el2.macho.adt")
    shutil.copyfile(f"{kc_out}.trustcache", stage / "xnu-el2.macho.trustcache")
    shutil.copyfile(f"{kc_out}.gpuaddon", stage / "xnu-el2.macho.gpuaddon")
    (stage / "unixnu-usb.toml").write_text(usb_menu_text)
    if merged_menu_text is not None:
        (stage / "el2.toml").write_text(merged_menu_text)

    order = [
        "el2boot.efi", "tcblaunch-1.exe", "e0a.dtb", "darwinboot-el2.efi",
        "xnu-el2.macho", "xnu-el2.macho.adt", "xnu-el2.macho.trustcache", "xnu-el2.macho.gpuaddon",
        "unixnu-usb.toml",
    ]
    if merged_menu_text is not None:
        order.append("el2.toml")
    manifest = "".join(f"{sha256_file(stage / fn)}  {fn}\n" for fn in order)
    # Not in the default menu's boot path: the first hardware check, and the DSP firmware of --usbc.
    extra = [(ROOT / "build/el2-build/sltest.efi", "sltest.efi")]
    if args.usbc:
        extra += [(fw, f"adsp/{fw.name}") for fw in (*ADSP_FW_FILES, *cdsp_fw)]
    for src, name in extra:
        if src.is_file():
            (stage / name).parent.mkdir(exist_ok=True)
            shutil.copyfile(src, stage / name)
            manifest += f"{sha256_file(stage / name)}  {name}\n"
        else:
            print(f"NOTE: {src} not found, {name} is not in the stage")
    (stage / "manifest.txt").write_text(manifest)
    print(f"=== {stage / 'manifest.txt'} ===")
    print(manifest.strip())


if __name__ == "__main__":
    main()
