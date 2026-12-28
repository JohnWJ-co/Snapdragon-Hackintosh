#!/usr/bin/env python3
"""Builds the W1/W2 EL2 Wi-Fi kernel collection (macOS 27.3 / 26C60):
- Strictly adds Wi-Fi (`com.x1e.driver.WifiProbe` + `com.x1e.driver.Wifi`) on top of the L1-passed P4 KC (84 members total)
- Keeps P4 X1EGopDisplay (-DX1E_V4_MINIMAL_GOP=1 -DX1E_V4_MANUAL_WDOG=1 -DX1E_IOMFB_26C60=1), X1ECpuMetal, X1EUsbXhci (SMMU 154->128)
- Links independent GPL-2.0 Ath12kWifi objects from build/ath12k/obj/ via plain-C nw_abi.h boundary (license isolation preserved)
- Packs WCN7850 firmware blobs offline from /lib/firmware/ath12k/WCN7850/hw2.0/ into git-ignored build/el2-wifi/kc-wifi.macho.gpuaddon
  (explicitly omits join.txt, BT firmware, and supplicant bundle — macOS disk already has /usr/local/libexec/x1e-wpa_supplicant & Keychain)
- Generates 8 GiB ADT with /chosen/darwinboot-memory-outside + /chosen/memory-map/GpuAddon; W1/W2 boot-args pass
  `memory-outside=0 outside-bs=0 outside-splash-tail=0` so XNU stays strictly inside the 8 GiB window while X1EWifi
  can still allocate its < 4 GiB 32-bit DMA pool from free low DDR.
- Hard build-time assertions: NO GPU, Bluetooth, Camera, USB4/TBT, ADSP, CDSP/NPU, Audio hardware, SCSI/MassStorage drivers.
- Output isolated to build/el2-wifi/ (never touches build/el2-p4/ or build/el2-g1/).
"""
import importlib.util
import json
import pathlib
import shutil
import subprocess as sp
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
HERE = pathlib.Path(__file__).resolve().parent
OUT = ROOT / "build/el2-wifi"

spec = importlib.util.spec_from_file_location("build_p4_kc", HERE / "build_p4_kc.py")
p4 = importlib.util.module_from_spec(spec)
spec.loader.exec_module(p4)

ALLOWED_NATIVE = set(p4.ALLOWED_NATIVE) | {"com.x1e.driver.WifiProbe", "com.x1e.driver.Wifi"}
FORBIDDEN_MEMBER_SUBSTRINGS = tuple(
    s for s in p4.FORBIDDEN_MEMBER_SUBSTRINGS if s not in ("Wifi", "WiFi", "Ath12k", "X1EWifi")
)


def compile_wifi_kexts(compile_obj, nroot: pathlib.Path):
    wdir = p4.TREE / "tools/stage1-kc/native-wifi"
    ath_inc = ROOT / "build/ath12k/src/include"
    ath_objs_json = ROOT / "build/ath12k/obj/objects.json"
    assert ath_inc.is_dir(), f"Missing Ath12kWifi include dir: {ath_inc}"
    assert ath_objs_json.is_file(), f"Missing Ath12kWifi objects.json: {ath_objs_json}"
    ath_objs = json.loads(ath_objs_json.read_text())
    assert len(ath_objs) > 0 and all(pathlib.Path(x).is_file() for x in ath_objs), "Missing prebuilt Ath12kWifi .o files"

    # 1. X1EWifiProbe (read-only PCIe4 + <4G outside + GpuAddon diagnostic probe)
    dp = nroot / "X1EWifiProbe"
    dp.mkdir(parents=True, exist_ok=True)
    pobj = dp / "X1EWifiProbe.o"
    compile_obj(wdir / "X1EWifiProbe.cpp", pobj, extra_flags=["-I", str(wdir)])
    pstrs = sp.check_output(["strings", str(pobj)], text=True)
    for req in ("DT darwinboot-memory-outside:", "DT GpuAddon:"):
        if req not in pstrs:
            sys.exit(f"W1 VIOLATION: expected string '{req}' missing from X1EWifiProbe.o")
    poj = dp / "objects.json"
    poj.write_text(json.dumps([str(pobj)], indent=2) + "\n")
    pmp = dp / "X1EWifiProbe.json"
    pmp.write_text(json.dumps({
        "name": "X1EWifiProbe",
        "bundle": "com.x1e.driver.WifiProbe",
        "version": "1.0.0",
        "objects": str(poj),
        "start": "_x1e_wifi_probe_start",
        "stop": "_x1e_wifi_probe_stop",
        "libraries": {
            "com.apple.kpi.iokit": "18.0.0",
            "com.apple.kpi.libkern": "18.0.0",
            "com.apple.kpi.mach": "18.0.0",
            "com.apple.kpi.unsupported": "18.0.0",
        },
        "personalities": {
            "X1EWifiProbe": {
                "CFBundleIdentifier": "com.x1e.driver.WifiProbe",
                "IOClass": "X1EWifiProbe",
                "IOProviderClass": "IOResources",
                "IOResourceMatch": "IOKit",
                "IOMatchCategory": "X1EWifiProbe",
            }
        },
    }, indent=2) + "\n")

    # 2. X1EWifi (BSD board + Apple80211 + AWDL + independent GPL-2.0 Ath12kWifi objects)
    dw = nroot / "X1EWifi"
    dw.mkdir(parents=True, exist_ok=True)
    wflags = ["-I", str(wdir), "-I", str(ath_inc)]
    wobjs = []
    for src_name in ("X1EWifi.cpp", "X1EApple80211.cpp", "X1EWifiAwdl.cpp"):
        obj = dw / (pathlib.Path(src_name).stem + ".o")
        compile_obj(wdir / src_name, obj, extra_flags=wflags)
        wobjs.append(str(obj))
    woj = dw / "objects.json"
    woj.write_text(json.dumps([*wobjs, *ath_objs], indent=2) + "\n")
    wmp = dw / "X1EWifi.json"
    wmp.write_text(json.dumps({
        "name": "X1EWifi",
        "bundle": "com.x1e.driver.Wifi",
        "version": "1.0.0",
        "objects": str(woj),
        "start": "_x1e_wifi_start",
        "stop": "_x1e_wifi_stop",
        "libraries": {
            "com.apple.kpi.iokit": "18.0.0",
            "com.apple.kpi.libkern": "18.0.0",
            "com.apple.kpi.mach": "18.0.0",
            "com.apple.kpi.bsd": "18.0.0",
            "com.apple.kpi.private": "18.0.0",
            "com.apple.kpi.unsupported": "18.0.0",
        },
        "personalities": {
            "X1EWifi": {
                "CFBundleIdentifier": "com.x1e.driver.Wifi",
                "IOClass": "X1EWifi",
                "IOProviderClass": "IOResources",
                "IOResourceMatch": "IOKit",
                "IOMatchCategory": "X1EWifi",
            }
        },
    }, indent=2) + "\n")
    print(f"Wi-Fi kexts compiled: X1EWifiProbe + X1EWifi (3 BSD objs + {len(ath_objs)} Ath12kWifi GPL objs)")
    return [pmp, wmp]


def main():
    assert p4.APPLE.exists() and p4.sha256_file(p4.APPLE) == p4.APPLE_SHA, f"bad 26C60 apple KC: {p4.APPLE}"
    image, seg = p4.WORK / "kernel-p3.macho", p4.WORK / "p3-segaddrs.json"
    assert image.exists() and seg.exists(), f"Missing P3 kernel/segaddrs: {image}"

    OUT.mkdir(parents=True, exist_ok=True)
    p4.OUT = OUT
    compile_obj = p4.make_compiler()
    manifests = p4.compile_natives(compile_obj)
    manifests.extend(compile_wifi_kexts(compile_obj, OUT / "native"))

    out = OUT / "kc-wifi.macho"
    p4.build_kc(image, seg, manifests, out)
    have = p4.members(out.read_bytes())
    print(f"members ({len(have)}):")
    for mname in sorted(have):
        print(" ", mname)

    got_native = {x for x in have if x.startswith("com.x1e.")}
    if got_native != ALLOWED_NATIVE:
        sys.exit(f"native kext mismatch: got={sorted(got_native)} want={sorted(ALLOWED_NATIVE)}")
    bad = [x for x in have if x not in p4.ALLOWED_APPLE_DEP_LIBS and any(s in x for s in FORBIDDEN_MEMBER_SUBSTRINGS)]
    if bad:
        sys.exit(f"FORBIDDEN hardware kexts in Wi-Fi KC: {bad}")

    if p4.K8K9_TC.exists():
        shutil.copyfile(p4.K8K9_TC, f"{out}.trustcache")
        print(f"copied 26C60 trustcache -> {out}.trustcache")

    # Pack strictly WCN7850 firmware blobs (amss.bin, m3.bin, board-2.bin); explicitly exclude join.txt / BT / bundle.
    addon_path = pathlib.Path(f"{out}.gpuaddon")
    sp.run([
        sys.executable, "-I", str(ROOT / "tools/stage5-wifi/make-wifi-addon.py"),
        "--fw-dir", "/lib/firmware/ath12k/WCN7850/hw2.0",
        "--bt-fw-dir", "/nonexistent",
        "--bundle", "/nonexistent",
        "--join", "/nonexistent",
        str(addon_path),
    ], check=True)
    assert addon_path.is_file() and addon_path.stat().st_size > 8_000_000

    # ADT includes /chosen/darwinboot-memory-outside (for <4 GiB 32-bit DMA pool) and /chosen/memory-map/GpuAddon.
    # Boot-args pass memory-outside=0 outside-bs=0 outside-splash-tail=0 so XNU stays strictly inside the 8 GiB window.
    sp.run([
        sys.executable, ROOT / "tools/stage1-kernel/build_x1e_adt.py",
        "--for-kc", "--no-ramdisk", "--addon", "--window-gib", "8",
        "--lp-sip0", "0x802", "--identity", "Mac17,11",
        "--output", f"{out}.adt",
    ], check=True)
    print(f"Wi-Fi KC + 8 GiB outside/addon ADT + .gpuaddon READY: {out}")


if __name__ == "__main__":
    main()
