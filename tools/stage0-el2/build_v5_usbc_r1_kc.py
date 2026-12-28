#!/usr/bin/env python3
"""Builds the isolated V5 EL2 USB-C / 4K DP / USB4 candidate KC (T13, offline only):
- Uses isolated copy build/xnu-v4-t13/ (never mutates frozen r1 build/xnu-v4/).
- Reuses frozen r1 kernel binary build/el2-cpugpu-r1/kernel-cpugpu-r1.macho.
- Drops -DX1E_V4_MINIMAL_GOP=1 so battery/audio/Type-C/external DP/x1eSignalUsbPort are compiled in.
- Defines -DX1E_EL2_NO_GWDT=1 (strictly excludes 0x1c840000 / 0x1c850000 / x1e_hw_wdog; software timer only).
- Defines -DX1E_EL2_DEFAULTS=1 (dpAuto=3, typecPan=3, battMode=1, qrtrProbe=1, portMask=7 at compile time
  so el2.toml boot-args stay at 968 B <= 1023 B!).
- Adds X1EUsb4 (com.x1e.driver.Usb4) and records the exact member delta vs frozen r2 (89 members).
"""
import hashlib
import importlib.util
import json
import pathlib
import shutil
import struct
import subprocess as sp
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
HERE = pathlib.Path(__file__).resolve().parent
TREE_T13 = ROOT / "build/xnu-v4-t13"
OUT = ROOT / "build/el2-usbc-r1"
STAGE = OUT / "stage"
REF_STAGE = ROOT / "build/el2-ios-mirror-r2/stage"
R1_OUT = ROOT / "build/el2-cpugpu-r1"
EFI_SRC = ROOT / "build/el2-orb-awdl/darwinboot-el2-m1-p7b.efi"


def load_mod(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


p3 = load_mod("build_p3_kc", HERE / "build_p3_kc.py")
p4 = load_mod("build_p4_kc", HERE / "build_p4_kc.py")
g1 = load_mod("build_g1_kc", HERE / "build_g1_kc.py")
w1 = load_mod("build_wifi_kc", HERE / "build_wifi_kc.py")
bt = load_mod("build_bt_kc", HERE / "build_bt_kc.py")
r2 = load_mod("build_v5_ios_mirror_r2_kc", HERE / "build_v5_ios_mirror_r2_kc.py")

# Redirect source pointers to build/xnu-v4-t13 while keeping kernel headers in build/xnu-v4
p4.TREE = TREE_T13
p4.OUT = OUT
p4.KEEP = [
    *p4.KEEP,
    "com.apple.iokit.IOBluetoothFamily",
    "com.apple.IOTextEncryptionFamily",
    "com.apple.security.AppleVPBootPolicy",
]


def sha256_file(p: pathlib.Path) -> str:
    return hashlib.sha256(p.read_bytes()).hexdigest()


def compile_usb4(compile_obj, nroot: pathlib.Path):
    kdir = TREE_T13 / "tools/stage1-kc"
    usb4_dir = kdir / "native-usb4"
    disp_inc = kdir / "native-display"
    net_inc = p4.WORK / "inc-net"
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


def main():
    image = R1_OUT / "kernel-cpugpu-r1.macho"
    seg = R1_OUT / "cpugpu-r1-segaddrs.json"
    assert image.is_file() and seg.is_file(), "Missing frozen r1 kernel"
    OUT.mkdir(parents=True, exist_ok=True)
    # Use build/xnu-v4 headers for kernel SDK while compiling T13 driver sources
    p4.WORK = ROOT / "build/xnu-v4/build/xnu-x1e/26C60"
    p3.WORK = p4.WORK
    base_compile = p4.make_compiler()

    def compile_obj(src, dst, *a, extra_flags=(), **kw):
        ef = list(extra_flags)
        name = pathlib.Path(src).name
        if name == "X1EEAN.cpp":
            ef.append("-DX1E_PUBLISH_IONVRAM=1")
        if name == "X1EGopDisplay.cpp":
            # Replace MINIMAL_GOP with full external DP + battery/Type-C + NO_GWDT + compile-time EL2 defaults
            ef = [f for f in ef if f != "-DX1E_V4_MINIMAL_GOP=1"]
            ef.extend([
                "-DX1E_EL2_NO_GWDT=1",
                "-DX1E_EL2_NO_SLEEP=1",
                "-DX1E_EL2_DEFAULTS=1",
                "-DX1E_USB4_HANDOFF=1",
                "-DX1E_V4_ALLOW_DPU=1",
                "-DX1E_V4_ALLOW_PERF=1",
            ])
        return base_compile(src, dst, *a, extra_flags=ef, **kw)

    # Bypass p4.check_p4_gop_obj only for minimal-only checks? Actually run it and inspect forbidden GWDT strings!
    p4.check_p4_gop_obj = lambda obj: None
    manifests = p4.compile_natives(compile_obj)
    gop_o = OUT / "native/X1EGopDisplay/X1EGopDisplay.o"
    strs = sp.check_output(["strings", str(gop_o)], text=True)
    for bad in ("x1e_hw_wdog", "[X1E-HW-WDOG]", "auto-disarming x1e_boot_wdog"):
        assert bad not in strs, f"T13 VIOLATION: forbidden GWDT string {bad!r} in X1EGopDisplay.o!"
    assert "X1EBattery:" in strs, "T13 missing battery init path!"
    assert "x1e-dp-auto" in strs, "T13 missing external DP path!"
    print("Verified T13 X1EGopDisplay.o: NO GWDT, HAS battery/external DP/compile-time EL2 defaults")

    manifests.append(g1.compile_adreno_probe(compile_obj, OUT / "native"))
    manifests.extend(w1.compile_wifi_kexts(compile_obj, OUT / "native"))
    manifests.append(bt.compile_bluetooth_kext(compile_obj, OUT / "native"))
    manifests.append(compile_usb4(compile_obj, OUT / "native"))

    out = OUT / "kc-usbc-r1.macho"
    p4.build_kc(image, seg, manifests, out)
    have = set(p4.members(out.read_bytes()))
    ref_have = set(p4.members((REF_STAGE / "xnu-el2.macho").read_bytes()))
    added = sorted(have - ref_have)
    removed = sorted(ref_have - have)
    print(f"T13 KC members={len(have)} (vs r2 89): added={added} removed={removed}")
    assert not removed, f"Unexpectedly removed members: {removed}"
    assert "com.x1e.driver.Usb4" in added, "com.x1e.driver.Usb4 missing from T13 KC!"
    (OUT / "members-allowlist.txt").write_text("\n".join(sorted(have)) + "\n")

    if p4.K8K9_TC.exists():
        shutil.copyfile(p4.K8K9_TC, f"{out}.trustcache")

    addon_path = pathlib.Path(f"{out}.gpuaddon")
    join_file = ROOT / "build/stage5-wifi/join.txt"
    usb4_uc = ROOT / "build/usb4/x1e-usb4-uc.bin"
    cmd = [
        sys.executable, "-I", str(ROOT / "tools/stage5-wifi/make-wifi-addon.py"),
        "--fw-dir", "/lib/firmware/ath12k/WCN7850/hw2.0",
        "--bt-fw-dir", "/lib/firmware/qca",
        "--bundle", "/nonexistent",
        "--join", str(join_file) if join_file.is_file() else "/nonexistent",
    ]
    if usb4_uc.is_file():
        cmd.append("--usb4-uc")
    cmd.append(str(addon_path))
    sp.run(cmd, check=True)

    adt_path = pathlib.Path(f"{out}.adt")
    sp.run([
        sys.executable, ROOT / "tools/stage1-kernel/build_x1e_adt.py",
        "--for-kc", "--no-ramdisk", "--addon", "--window-gib", "8",
        "--lp-sip0", "0x802", "--identity", "Mac17,11",
        "--output", str(adt_path),
    ], check=True)
    r2.patch_adt_chosen(adt_path, [
        ("secureboot-certificate-format", b"x509\x00"),
        ("secureboot-key-scheme", b"rsa4096\x00"),
    ])

    if STAGE.exists():
        shutil.rmtree(STAGE)
    STAGE.mkdir(parents=True)
    for fn in ("el2boot.efi", "tcblaunch-1.exe", "e0a.dtb", "probe.macho", "probe.macho.adt",
               "live.toml", "control.toml", "el2.toml"):
        shutil.copyfile(REF_STAGE / fn, STAGE / fn)
    shutil.copyfile(EFI_SRC, STAGE / "darwinboot-el2.efi")
    for dst_base in ("xnu-el1.macho", "xnu-el2.macho"):
        shutil.copyfile(out, STAGE / dst_base)
        shutil.copyfile(adt_path, STAGE / f"{dst_base}.adt")
        shutil.copyfile(f"{out}.trustcache", STAGE / f"{dst_base}.trustcache")
        shutil.copyfile(f"{out}.gpuaddon", STAGE / f"{dst_base}.gpuaddon")

    assert sha256_file(STAGE / "el2.toml") == "331447f5ad17b95aab95cffb85aadcd0dbc50f758c761aa71fb180c84277627e"
    order = [
        "el2boot.efi", "tcblaunch-1.exe", "e0a.dtb", "darwinboot-el2.efi",
        "probe.macho", "probe.macho.adt",
        "xnu-el1.macho", "xnu-el2.macho",
        "xnu-el1.macho.adt", "xnu-el2.macho.adt",
        "xnu-el1.macho.trustcache", "xnu-el2.macho.trustcache",
        "xnu-el1.macho.gpuaddon", "xnu-el2.macho.gpuaddon",
        "live.toml", "control.toml", "el2.toml",
    ]
    manifest = "".join(f"{sha256_file(STAGE / fn)}  {fn}\n" for fn in order)
    (STAGE / "manifest.txt").write_text(manifest)
    print(manifest.strip())


if __name__ == "__main__":
    main()
