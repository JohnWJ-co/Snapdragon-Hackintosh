#!/usr/bin/env python3
"""Builds the isolated V5 CPU/GPU R2 EL2 kernel collections (T11, offline only):
- Uses isolated tree build/xnu-v4-t11/ (never mutates frozen r1 build/xnu-v4/).
- Includes 0053..0058 + ArmCpuIrqStormGuard (#8) for --variant no-pfz.
- Adds 0059 (config_arm_pfz) and fully clears obj tree for --variant with-pfz.
- Preserves exact 89 members, X1EEAN IONVRAM, ADT secureboot props, live.toml & el2.toml byte-for-byte.
"""
import argparse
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
TREE_T11 = ROOT / "build/xnu-v4-t11"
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

# Redirect all module tree pointers strictly to isolated build/xnu-v4-t11
p3.TREE = TREE_T11
p3.WORK = TREE_T11 / "build/xnu-x1e/26C60"
p4.TREE = TREE_T11
p4.WORK = TREE_T11 / "build/xnu-x1e/26C60"


def sha256_file(p: pathlib.Path) -> str:
    return hashlib.sha256(p.read_bytes()).hexdigest()


def link_kernel(out_dir: pathlib.Path, relink_all_objs: bool):
    seg = out_dir / "cpugpu-r2-segaddrs.sh"
    image = out_dir / "kernel-cpugpu-r2.macho"
    plain = TREE_T11 / "build/efi/kernel-x1e.macho"
    if not plain.exists():
        plain = ROOT / "build/xnu-v4/build/efi/kernel-x1e.macho"
    assert plain.exists(), f"Missing plain kernel: {plain}"

    base_26c60 = TREE_T11 / "build/xnu-x1e/26C60"
    if relink_all_objs:
        for sub in ("obj", "dst", "sym", "tmp", "cache"):
            p = base_26c60 / sub
            if p.is_dir():
                print(f"Clearing isolated {sub} tree for clean rebuild: {p}")
                shutil.rmtree(p)
            p.mkdir(parents=True, exist_ok=True)
    else:
        obj_root = base_26c60 / "obj"
        for rel in (
            "DEVELOPMENT_ARM64_BCM2837/osfmk/DEVELOPMENT/pmap.o",
            "DEVELOPMENT_ARM64_BCM2837/osfmk/DEVELOPMENT/video_console.o",
            "DEVELOPMENT_ARM64_BCM2837/osfmk/DEVELOPMENT/vm_apple_protect.o",
            "DEVELOPMENT_ARM64_BCM2837/bsd/DEVELOPMENT/kern_memorystatus.o",
            "DEVELOPMENT_ARM64_BCM2837/osfmk/DEVELOPMENT/machine_routines_common.o",
        ):
            op = obj_root / rel
            if op.exists():
                op.unlink()
                print(f"Removed stale obj: {rel}")

    layout = lambda k: sp.run(
        [sys.executable, ROOT / "tools/stage1-kc/kc_layout_x1e.py", p3.DVM, p3.APPLE, k, "--write", seg],
        check=True, stdout=sp.PIPE, text=True,
    ).stdout

    seed_kern = R1_OUT / "kernel-cpugpu-r1.macho"
    layout(seed_kern if seed_kern.is_file() else plain)

    for attempt in range(4):
        before = seg.read_bytes()
        env = os.environ | {
            "X1E_KC_PROFILE": "26C60",
            "XNU_NATIVE_TRUST_CACHE": "1",
            "XNU_KC_SEGADDRS": sp.run(["bash", seg], check=True, stdout=sp.PIPE, text=True).stdout,
            "KERNEL_OUT": str(image),
        }
        with open(out_dir / f"cpugpu-r2-link-{attempt}.log", "w") as log:
            sp.run(
                ["bash", TREE_T11 / "tools/stage1-kernel/build-xnu-x1e.sh"],
                check=True, env=env, stdout=log, stderr=sp.STDOUT,
            )
        layout(image)
        if seg.read_bytes() == before:
            print(f"26C60 cpugpu-r2 kernel linked & converged (attempt {attempt + 1}) -> {image}")
            return image, seg.with_suffix(".json")
    sys.exit("cpugpu-r2 kernel segment addresses did not settle")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--variant", choices=["no-pfz", "with-pfz"], required=True)
    args = ap.parse_args()

    out_dir = ROOT / "build/el2-cpugpu-r2" / args.variant
    stage_dir = out_dir / "stage"
    out_dir.mkdir(parents=True, exist_ok=True)

    assert p4.APPLE.exists() and p4.sha256_file(p4.APPLE) == p4.APPLE_SHA
    assert EFI_SRC.is_file() and REF_STAGE.is_dir()

    image, seg = link_kernel(out_dir, relink_all_objs=True)

    nm_out = sp.check_output(["llvm-nm", str(image)], text=True)
    for sym in ("ml_timebase_fast_trap", "x1e_range_tlbi_available", "x1e_mmap_large_align",
                "_sysctl__kern_hv_support", "_nullfs_vfsops"):
        assert sym in nm_out, f"MISSING required kernel symbol: {sym}"
    k_strs = sp.check_output(["strings", str(image)], text=True)
    assert "IRQ storm guard masked INTID" in k_strs, "Missing ArmCpuIrqStormGuard string in kernel!"
    print("Verified kernel symbols and ArmCpuIrqStormGuard string")

    p4.OUT = out_dir
    p4.KEEP = [
        *p4.KEEP,
        "com.apple.iokit.IOBluetoothFamily",
        "com.apple.IOTextEncryptionFamily",
        "com.apple.security.AppleVPBootPolicy",
    ]
    p4.GOP_EXTRA_DEFINES = ["-DX1E_V4_ALLOW_DPU=1", "-DX1E_V4_ALLOW_PERF=1"]
    base_compile = p4.make_compiler()

    def compile_obj(src, dst, *a, extra_flags=(), **kw):
        ef = list(extra_flags)
        if pathlib.Path(src).name == "X1EEAN.cpp":
            ef.append("-DX1E_PUBLISH_IONVRAM=1")
        return base_compile(src, dst, *a, extra_flags=ef, **kw)

    manifests = p4.compile_natives(compile_obj)
    manifests.append(g1.compile_adreno_probe(compile_obj, out_dir / "native"))
    manifests.extend(w1.compile_wifi_kexts(compile_obj, out_dir / "native"))
    manifests.append(bt.compile_bluetooth_kext(compile_obj, out_dir / "native"))

    out = out_dir / f"kc-cpugpu-r2-{args.variant}.macho"
    p4.build_kc(image, seg, manifests, out)
    have = set(p4.members(out.read_bytes()))
    ref_have = set(p4.members((REF_STAGE / "xnu-el2.macho").read_bytes()))
    assert have == ref_have, f"member mismatch: +{sorted(have-ref_have)} -{sorted(ref_have-have)}"
    print(f"Verified exact {len(have)} members ({args.variant})")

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

    if stage_dir.exists():
        shutil.rmtree(stage_dir)
    stage_dir.mkdir(parents=True)
    for fn in ("el2boot.efi", "tcblaunch-1.exe", "e0a.dtb", "probe.macho", "probe.macho.adt",
               "live.toml", "control.toml", "el2.toml"):
        shutil.copyfile(REF_STAGE / fn, stage_dir / fn)
    shutil.copyfile(EFI_SRC, stage_dir / "darwinboot-el2.efi")
    for dst_base in ("xnu-el1.macho", "xnu-el2.macho"):
        shutil.copyfile(out, stage_dir / dst_base)
        shutil.copyfile(adt_path, stage_dir / f"{dst_base}.adt")
        shutil.copyfile(f"{out}.trustcache", stage_dir / f"{dst_base}.trustcache")
        shutil.copyfile(f"{out}.gpuaddon", stage_dir / f"{dst_base}.gpuaddon")

    assert sha256_file(stage_dir / "live.toml") == "2194978235d0235c1faec29e49e51a8dfbe80dad32a16b6782f140f22d1a86b9"
    assert (stage_dir / "el2.toml").read_bytes() == (REF_STAGE / "el2.toml").read_bytes()
    assert sha256_file(stage_dir / "el2.toml") == "331447f5ad17b95aab95cffb85aadcd0dbc50f758c761aa71fb180c84277627e"

    order = [
        "el2boot.efi", "tcblaunch-1.exe", "e0a.dtb", "darwinboot-el2.efi",
        "probe.macho", "probe.macho.adt",
        "xnu-el1.macho", "xnu-el2.macho",
        "xnu-el1.macho.adt", "xnu-el2.macho.adt",
        "xnu-el1.macho.trustcache", "xnu-el2.macho.trustcache",
        "xnu-el1.macho.gpuaddon", "xnu-el2.macho.gpuaddon",
        "live.toml", "control.toml", "el2.toml",
    ]
    manifest = "".join(f"{sha256_file(stage_dir / fn)}  {fn}\n" for fn in order)
    (stage_dir / "manifest.txt").write_text(manifest)
    print(f"=== {stage_dir}/manifest.txt ===")
    print(manifest.strip())


if __name__ == "__main__":
    main()
