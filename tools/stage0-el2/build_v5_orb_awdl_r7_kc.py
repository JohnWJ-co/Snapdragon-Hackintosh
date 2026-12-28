#!/usr/bin/env python3
"""Builds the isolated V5 OrbStack + AWDL-R7 (TX A-MPDU root-cause fix: stock mode-0 4-Ring REO in STA+AWDL coex
matching 530v2 26.39 MiB/s, hardware TQM TX BA warmup gate >=24 tx / >=16 compl_ok / >=600ms on non-blind 5745 MHz
before SCC switch to 5765 MHz, disable software fake ssn=0 ADDBA Req in NATIVE_WIFI dp_mode=4 to prevent firmware
TQM BA collision / txdelba, plus R6 21B TLV 0x0C + 0-slot SCC match + unthrottled 512-frame SCC drain + bcn_intval=1000
+ nullfs + IOTextEncryptionFamily) EL2 kernel collection (88 members) and frozen stage strictly into
build/el2-orb-awdl-r7/ and build/el2-orb-awdl-r7/stage/.
Never touches any historical frozen package (r1..r6).
"""
import hashlib
import importlib.util
import os
import pathlib
import shutil
import struct
import subprocess as sp
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
HERE = pathlib.Path(__file__).resolve().parent
OUT = ROOT / "build/el2-orb-awdl-r7"
STAGE = OUT / "stage"
REF_STAGE = ROOT / "build/el2-bt3b-p7a/stage"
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


def sha256_file(p: pathlib.Path) -> str:
    return hashlib.sha256(p.read_bytes()).hexdigest()


def link_kernel():
    seg = OUT / "orb-awdl-r7-segaddrs.sh"
    image = OUT / "kernel-orb-awdl-r7.macho"
    r4_img = ROOT / "build/el2-orb-awdl-r4/kernel-orb-awdl-r4.macho"
    r4_seg = ROOT / "build/el2-orb-awdl-r4/orb-awdl-r4-segaddrs.json"
    if r4_img.is_file() and r4_seg.is_file():
        shutil.copyfile(r4_img, image)
        shutil.copyfile(r4_seg, seg.with_suffix(".json"))
        print(f"Reused already-converged 26C60 kernel (with nullfs + hv_support) -> {image}")
        return image, seg.with_suffix(".json")
    plain = p3.TREE / "build/efi/kernel-x1e.macho"
    assert plain.exists(), f"Missing freshly built v4 kernel: {plain}"
    layout = lambda k: sp.run(
        [sys.executable, ROOT / "tools/stage1-kc/kc_layout_x1e.py", p3.DVM, p3.APPLE, k, "--write", seg],
        check=True, stdout=sp.PIPE, text=True,
    ).stdout
    layout(plain)
    for _ in range(4):
        before = seg.read_bytes()
        env = os.environ | {
            "X1E_KC_PROFILE": "26C60",
            "XNU_NATIVE_TRUST_CACHE": "1",
            "XNU_KC_SEGADDRS": sp.run(["bash", seg], check=True, stdout=sp.PIPE, text=True).stdout,
            "KERNEL_OUT": str(image),
        }
        with open(OUT / "orb-awdl-r7-link.log", "w") as log:
            sp.run(["bash", p3.TREE / "tools/stage1-kernel/build-xnu-x1e.sh"], check=True, env=env, stdout=log, stderr=sp.STDOUT)
        layout(image)
        if seg.read_bytes() == before:
            print(f"26C60 orb-awdl-r7 kernel linked & converged -> {image}")
            return image, seg.with_suffix(".json")
    sys.exit("orb-awdl-r7 kernel segment addresses did not settle")


def main():
    assert p4.APPLE.exists() and p4.sha256_file(p4.APPLE) == p4.APPLE_SHA, f"bad 26C60 apple KC: {p4.APPLE}"
    assert EFI_SRC.is_file(), f"Missing {EFI_SRC}; run tools/stage0-el2/build-efi-m1-p7b.sh first"
    assert REF_STAGE.is_dir(), f"Missing reference stage {REF_STAGE}"

    OUT.mkdir(parents=True, exist_ok=True)
    image, seg = link_kernel()

    p4.OUT = OUT
    p4.KEEP = [*p4.KEEP, "com.apple.iokit.IOBluetoothFamily", "com.apple.IOTextEncryptionFamily"]
    p4.GOP_EXTRA_DEFINES = ["-DX1E_V4_ALLOW_DPU=1", "-DX1E_V4_ALLOW_PERF=1"]
    compile_obj = p4.make_compiler()
    manifests = p4.compile_natives(compile_obj)

    gop_o = OUT / "native/X1EGopDisplay/X1EGopDisplay.o"
    strs = sp.check_output(["strings", str(gop_o)], text=True)
    assert "DPU beam sync on" in strs
    assert "G4b Plan-A CB" in strs
    assert "V4 perf GOP mode active" in strs
    for bad in ("x1e_hw_wdog", "[X1E-HW-WDOG]", "auto-disarming x1e_boot_wdog"):
        assert bad not in strs, f"GOP VIOLATION: forbidden string {bad!r}!"

    manifests.append(g1.compile_adreno_probe(compile_obj, OUT / "native"))
    manifests.extend(w1.compile_wifi_kexts(compile_obj, OUT / "native"))
    manifests.append(bt.compile_bluetooth_kext(compile_obj, OUT / "native"))

    out = OUT / "kc-orb-awdl-r7.macho"
    p4.build_kc(image, seg, manifests, out)
    have = set(p4.members(out.read_bytes()))
    ref_have = set(p4.members((REF_STAGE / "xnu-el2.macho").read_bytes()))
    expected = ref_have | {"com.apple.IOTextEncryptionFamily"}
    assert have == expected, f"member mismatch: +{sorted(have-expected)} -{sorted(expected-have)}"
    print("Verified exact 88 members (BT3b-P7A 87 + com.apple.IOTextEncryptionFamily)")

    got_native = {x for x in have if x.startswith("com.x1e.")}
    assert got_native == bt.ALLOWED_NATIVE, f"native mismatch: {sorted(got_native)}"
    bad = [x for x in have if x not in p4.ALLOWED_APPLE_DEP_LIBS and any(s in x for s in bt.FORBIDDEN_MEMBER_SUBSTRINGS)]
    assert not bad, f"FORBIDDEN hardware kexts in KC: {bad}"

    nm_out = sp.check_output(["llvm-nm", str(image)], text=True)
    assert "_sysctl__kern_hv_support" in nm_out and "_nullfs_vfsops" in nm_out
    print("Verified kernel symbols: _sysctl__kern_hv_support + _nullfs_vfsops")

    if p4.K8K9_TC.exists():
        shutil.copyfile(p4.K8K9_TC, f"{out}.trustcache")

    addon_path = pathlib.Path(f"{out}.gpuaddon")
    join_file = ROOT / "build/stage5-wifi/join.txt"
    sp.run([
        sys.executable, "-I", str(ROOT / "tools/stage5-wifi/make-wifi-addon.py"),
        "--fw-dir", "/lib/firmware/ath12k/WCN7850/hw2.0",
        "--bt-fw-dir", "/lib/firmware/qca",
        "--bundle", "/nonexistent",
        "--join", str(join_file) if join_file.is_file() else "/nonexistent",
        str(addon_path),
    ], check=True)
    raw = addon_path.read_bytes()
    magic, tag, cnt, tot = struct.unpack_from("<8s4sIQ", raw, 0)
    assert magic == b"NGPUADD2" and tag == b"X1EW" and tot == len(raw)

    sp.run([
        sys.executable, ROOT / "tools/stage1-kernel/build_x1e_adt.py",
        "--for-kc", "--no-ramdisk", "--addon", "--window-gib", "8",
        "--lp-sip0", "0x802", "--identity", "Mac17,11",
        "--output", f"{out}.adt",
    ], check=True)

    if STAGE.exists():
        shutil.rmtree(STAGE)
    STAGE.mkdir(parents=True)
    for fn in ("el2boot.efi", "tcblaunch-1.exe", "e0a.dtb", "probe.macho", "probe.macho.adt",
               "live.toml", "control.toml", "el2.toml"):
        shutil.copyfile(REF_STAGE / fn, STAGE / fn)
    shutil.copyfile(EFI_SRC, STAGE / "darwinboot-el2.efi")
    for dst_base in ("xnu-el1.macho", "xnu-el2.macho"):
        shutil.copyfile(out, STAGE / dst_base)
        shutil.copyfile(f"{out}.adt", STAGE / f"{dst_base}.adt")
        shutil.copyfile(f"{out}.trustcache", STAGE / f"{dst_base}.trustcache")
        shutil.copyfile(f"{out}.gpuaddon", STAGE / f"{dst_base}.gpuaddon")

    assert sha256_file(STAGE / "live.toml") == "2194978235d0235c1faec29e49e51a8dfbe80dad32a16b6782f140f22d1a86b9"
    import tomllib
    cfg = tomllib.loads((STAGE / "el2.toml").read_text())
    el2_entry = [e for e in cfg["entry"] if e["id"] == cfg["boot"]["default"]][0]
    args_str = el2_entry["args"]
    assert len(args_str.encode()) < 1023, f"boot-args too long: {len(args_str.encode())}"
    assert "x1e-boot-wdog=300" in args_str and "x1e-gpu-preempt=0" in args_str and "x1e-awdl-dp=4" in args_str
    print(f"el2.toml verified: default={cfg['boot']['default']} args={len(args_str.encode())} B (< 1023 B)")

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
    print("=== build/el2-orb-awdl-r7/stage/manifest.txt ===")
    print(manifest.strip())


if __name__ == "__main__":
    main()
