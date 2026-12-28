#!/usr/bin/env python3
"""Builds the G5M+BT (+AWDL-ready) EL2 kernel collection (86 members):
- Uses the converged M1 v4 kernel (build/el2-m1/kernel-m1.macho: x1e_uvms + x1e_vm_dev outside 30 GiB)
- Preserves all 85 G5M members (P4 82 + WifiProbe + Wifi [with X1EWifiAwdl + independent GPL Ath12kWifi] + AdrenoProbe)
- Strictly adds 1 native kext: com.x1e.driver.Bluetooth (pure MMIO GENI UART SE6 + QCA WCN7850 + /dev/cu.BLTH + GIC RX IRQ)
- Compiles X1EGopDisplay with -DX1E_V4_ALLOW_DPU=1 -DX1E_V4_ALLOW_PERF=1 (0 GWDT / 0 auto-disarm / 0 SMC)
- Packs WCN7850 Wi-Fi + Bluetooth firmware (hmtbtfw20.tlv, hmtnv20.b112, hmtnv20.bin) offline from /lib/firmware/
  into git-ignored build/el2-bt/kc-bt.macho.gpuaddon (never commits any firmware or join.txt to git)
- Output strictly isolated to build/el2-bt/ (never overwrites build/el2-g5m/ or any historical frozen package).
"""
import importlib.util
import json
import pathlib
import shutil
import subprocess as sp
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
HERE = pathlib.Path(__file__).resolve().parent
OUT = ROOT / "build/el2-bt2b"


def load_mod(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


p4 = load_mod("build_p4_kc", HERE / "build_p4_kc.py")
g1 = load_mod("build_g1_kc", HERE / "build_g1_kc.py")
w1 = load_mod("build_wifi_kc", HERE / "build_wifi_kc.py")

ALLOWED_NATIVE = set(p4.ALLOWED_NATIVE) | {
    "com.x1e.driver.AdrenoProbe",
    "com.x1e.driver.WifiProbe",
    "com.x1e.driver.Wifi",
    "com.x1e.driver.Bluetooth",
}
FORBIDDEN_MEMBER_SUBSTRINGS = tuple(
    s for s in p4.FORBIDDEN_MEMBER_SUBSTRINGS
    if s not in ("Adreno", "GPU", "Wifi", "WiFi", "Ath12k", "X1EWifi", "Bluetooth", "X1EBluetooth")
)


def compile_bluetooth_kext(compile_obj, nroot: pathlib.Path) -> pathlib.Path:
    bt_dir = p4.TREE / "tools/stage1-kc/native-bt"
    bt_out = nroot / "X1EBluetooth"
    bt_out.mkdir(parents=True, exist_ok=True)

    c_srcs = ("X1EGeniUart.c", "X1EQcaBt.c", "X1EBtH4.c", "X1EBtTty.c")
    objs = []
    for name in c_srcs:
        obj = bt_out / (pathlib.Path(name).stem + ".o")
        compile_obj(bt_dir / name, obj, extra_flags=["-I", str(bt_dir)], is_c=True)
        objs.append(obj)

    cpp_obj = bt_out / "X1EBluetooth.o"
    compile_obj(
        bt_dir / "X1EBluetooth.cpp",
        cpp_obj,
        extra_flags=["-I", str(bt_dir), "-DX1E_LAA_PREFIX=0x02,0x58,0x31,0x45"],
    )
    objs.append(cpp_obj)

    # Hard audit: zero SMC / HVC / GWDT instructions or strings across all BT objects
    for o in objs:
        dis = sp.check_output(["llvm-objdump", "-d", str(o)], text=True)
        for bad_insn in ("\tsmc\t", "\thvc\t"):
            assert bad_insn not in dis.lower(), f"BT VIOLATION: forbidden instruction {bad_insn!r} in {o.name}"
        strs = sp.check_output(["strings", str(o)], text=True)
        for bad_s in ("x1e_hw_wdog", "[X1E-HW-WDOG]", "auto-disarming"):
            assert bad_s not in strs, f"BT VIOLATION: forbidden string {bad_s!r} in {o.name}"

    oj = bt_out / "objects.json"
    oj.write_text(json.dumps([str(x) for x in objs], indent=2) + "\n")
    mp = bt_out / "X1EBluetooth.json"
    mp.write_text(json.dumps({
        "name": "X1EBluetooth",
        "bundle": "com.x1e.driver.Bluetooth",
        "version": "1.0.0",
        "objects": str(oj),
        "start": "_x1e_bt_start",
        "stop": "_x1e_bt_stop",
        "libraries": {
            "com.apple.kpi.iokit": "18.0.0",
            "com.apple.kpi.libkern": "18.0.0",
            "com.apple.kpi.mach": "18.0.0",
            "com.apple.kpi.bsd": "18.0.0",
            "com.apple.kpi.private": "18.0.0",
            "com.apple.kpi.unsupported": "18.0.0",
        },
        "personalities": {
            "X1EBluetooth": {
                "CFBundleIdentifier": "com.x1e.driver.Bluetooth",
                "IOClass": "X1EBluetooth",
                "IOProviderClass": "IOResources",
                "IOResourceMatch": "IOKit",
                "IOMatchCategory": "X1EBluetooth",
            }
        },
    }, indent=2) + "\n")
    print(f"Bluetooth kext compiled & audited OK: {len(objs)} objs (0 SMC / 0 HVC / 0 GWDT)")
    return mp


def main():
    assert p4.APPLE.exists() and p4.sha256_file(p4.APPLE) == p4.APPLE_SHA, f"bad 26C60 apple KC: {p4.APPLE}"
    image = ROOT / "build/el2-m1/kernel-m1.macho"
    seg = ROOT / "build/el2-m1/m1-segaddrs.json"
    assert image.exists() and seg.exists(), f"Missing M1 converged kernel/segaddrs: {image}"

    OUT.mkdir(parents=True, exist_ok=True)
    p4.OUT = OUT
    p4.KEEP = [*p4.KEEP, "com.apple.iokit.IOBluetoothFamily"]
    p4.GOP_EXTRA_DEFINES = ["-DX1E_V4_ALLOW_DPU=1", "-DX1E_V4_ALLOW_PERF=1"]
    compile_obj = p4.make_compiler()
    manifests = p4.compile_natives(compile_obj)

    gop_o = OUT / "native/X1EGopDisplay/X1EGopDisplay.o"
    strs = sp.check_output(["strings", str(gop_o)], text=True)
    assert "DPU beam sync on" in strs
    assert "G4b Plan-A CB" in strs
    assert "G4b Plan-B redirected" in strs
    assert "V4 perf GOP mode active" in strs
    assert "V4 minimal GOP mode skips DPU" not in strs
    assert "R1 cursor sysctls registered" not in strs
    for bad in ("x1e_hw_wdog", "[X1E-HW-WDOG]", "auto-disarming x1e_boot_wdog"):
        assert bad not in strs, f"BT X1EGopDisplay VIOLATION: forbidden string {bad!r}!"
    print("G5M+BT GOP asserts OK (DPU Plan-A/B + SCMI cpufreq/memlat/tsens; 0 GWDT / 0 auto-disarm)")

    manifests.append(g1.compile_adreno_probe(compile_obj, OUT / "native"))
    manifests.extend(w1.compile_wifi_kexts(compile_obj, OUT / "native"))
    manifests.append(compile_bluetooth_kext(compile_obj, OUT / "native"))

    out = OUT / "kc-bt2b.macho"
    p4.build_kc(image, seg, manifests, out)
    have = p4.members(out.read_bytes())
    g5m_have = set(p4.members((ROOT / "build/el2-g5m/kc-g5m.macho").read_bytes()))
    added = sorted(set(have) - g5m_have)
    print(f"members ({len(have)}), delta vs G5M ({len(added)}): {added}")

    got_native = {x for x in have if x.startswith("com.x1e.")}
    if got_native != ALLOWED_NATIVE:
        sys.exit(f"native kext mismatch: got={sorted(got_native)} want={sorted(ALLOWED_NATIVE)}")
    bad = [x for x in have if x not in p4.ALLOWED_APPLE_DEP_LIBS and any(s in x for s in FORBIDDEN_MEMBER_SUBSTRINGS)]
    if bad:
        sys.exit(f"FORBIDDEN hardware kexts in BT KC: {bad}")

    if p4.K8K9_TC.exists():
        shutil.copyfile(p4.K8K9_TC, f"{out}.trustcache")
        print(f"copied 26C60 trustcache -> {out}.trustcache")

    # Pack WCN7850 Wi-Fi + Bluetooth firmware offline from /lib/firmware/ (plus local git-ignored join.txt if present)
    addon_path = pathlib.Path(f"{out}.gpuaddon")
    join_file = ROOT / "build/stage5-wifi/join.txt"
    cmd = [
        sys.executable, "-I", str(ROOT / "tools/stage5-wifi/make-wifi-addon.py"),
        "--fw-dir", "/lib/firmware/ath12k/WCN7850/hw2.0",
        "--bt-fw-dir", "/lib/firmware/qca",
        "--bundle", "/nonexistent",
        "--join", str(join_file) if join_file.is_file() else "/nonexistent",
        str(addon_path),
    ]
    sp.run(cmd, check=True)
    assert addon_path.is_file() and addon_path.stat().st_size > 9_000_000

    # Verify required Wi-Fi + BT blobs are present in addon header
    import struct
    raw = addon_path.read_bytes()
    magic, tag, cnt, tot = struct.unpack_from("<8s4sIQ", raw, 0)
    assert magic == b"NGPUADD2" and tag == b"X1EW" and tot == len(raw)
    names = {struct.unpack_from("<48sQQ", raw, 24 + i * 64)[0].rstrip(b"\0").decode() for i in range(cnt)}
    for req in ("amss.bin", "m3.bin", "board-2.bin", "hmtbtfw20.tlv", "hmtnv20.b112", "hmtnv20.bin"):
        assert req in names, f"missing required blob {req} in {addon_path}"
    print(f"Verified addon blobs ({cnt}): {sorted(n for n in names if n != 'join.txt')}" +
          (" + local join.txt" if "join.txt" in names else ""))

    sp.run([
        sys.executable, ROOT / "tools/stage1-kernel/build_x1e_adt.py",
        "--for-kc", "--no-ramdisk", "--addon", "--window-gib", "8",
        "--lp-sip0", "0x802", "--identity", "Mac17,11",
        "--output", f"{out}.adt",
    ], check=True)
    print(f"G5M+BT (86 members, ~30 GiB + Full GPU + 90Hz + Wi-Fi + BT + AWDL-ready) KC READY: {out}")


if __name__ == "__main__":
    main()
