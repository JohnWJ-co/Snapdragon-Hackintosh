#!/usr/bin/env python3
"""Builds the isolated V5 CPU/GPU R1 EL2 kernel collection (T2):
- Re-links 26C60 kernel with 0050 (fast timebase traps, PR 150),
  0051 (batched refmod clear, PR 151), 0052 (large anon mmap natural align, PR 124)
  on top of r2 (0048 nullfs + 0049 commpage APA/GPA PAuth/FPAC + hv_support).
- Compiles native drivers with PR 145 (incomplete manifest wait) and PR 137 (hold last frame).
- Strictly preserves 89 members, X1EEAN IONVRAM, ADT secureboot props, live.toml & el2.toml byte-for-byte.
- Output isolated to build/el2-cpugpu-r1/ and build/el2-cpugpu-r1/stage/.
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
OUT = ROOT / "build/el2-cpugpu-r1"
STAGE = OUT / "stage"
REF_STAGE = ROOT / "build/el2-ios-mirror-r2/stage"
R2_OUT = ROOT / "build/el2-ios-mirror-r2"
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


def sha256_file(p: pathlib.Path) -> str:
    return hashlib.sha256(p.read_bytes()).hexdigest()


def link_kernel(relink_all_objs=False):
    seg = OUT / "cpugpu-r1-segaddrs.sh"
    image = OUT / "kernel-cpugpu-r1.macho"
    plain = p3.TREE / "build/efi/kernel-x1e.macho"
    assert plain.exists(), f"Missing v4 plain kernel: {plain}"

    # 强制删除受 0050/0051/0052 影响的 .o 与 genassym/assym.s，确保重新生成汇编偏移并编入新实现
    obj_root = p3.TREE / "build/xnu-x1e/26C60/obj"
    if relink_all_objs and obj_root.is_dir():
        print(f"Clearing obj tree for BCM2837.h config change: {obj_root}")
        shutil.rmtree(obj_root)
    else:
        for rel in (
            "DEVELOPMENT_ARM64_BCM2837/osfmk/DEVELOPMENT/genassym.o",
            "DEVELOPMENT_ARM64_BCM2837/osfmk/DEVELOPMENT/assym.s",
            "DEVELOPMENT_ARM64_BCM2837/osfmk/DEVELOPMENT/locore.o",
            "DEVELOPMENT_ARM64_BCM2837/osfmk/DEVELOPMENT/machine_routines.o",
            "DEVELOPMENT_ARM64_BCM2837/osfmk/DEVELOPMENT/pmap.o",
            "DEVELOPMENT_ARM64_BCM2837/pexpert/DEVELOPMENT/pe_identify_machine.o",
            "DEVELOPMENT_ARM64_BCM2837/bsd/DEVELOPMENT/kern_mman.o",
        ):
            op = obj_root / rel
            if op.exists():
                op.unlink()
                print(f"Removed stale obj: {rel}")

    layout = lambda k: sp.run(
        [sys.executable, ROOT / "tools/stage1-kc/kc_layout_x1e.py", p3.DVM, p3.APPLE, k, "--write", seg],
        check=True, stdout=sp.PIPE, text=True,
    ).stdout

    r2_kern = R2_OUT / "kernel-ios-mirror-r2.macho"
    seed = r2_kern if r2_kern.is_file() else plain
    layout(seed)

    for attempt in range(4):
        before = seg.read_bytes()
        env = os.environ | {
            "X1E_KC_PROFILE": "26C60",
            "XNU_NATIVE_TRUST_CACHE": "1",
            "XNU_KC_SEGADDRS": sp.run(["bash", seg], check=True, stdout=sp.PIPE, text=True).stdout,
            "KERNEL_OUT": str(image),
        }
        with open(OUT / f"cpugpu-r1-link-{attempt}.log", "w") as log:
            sp.run(
                ["bash", p3.TREE / "tools/stage1-kernel/build-xnu-x1e.sh"],
                check=True, env=env, stdout=log, stderr=sp.STDOUT,
            )
        layout(image)
        if seg.read_bytes() == before:
            print(f"26C60 cpugpu-r1 kernel linked & converged (attempt {attempt + 1}) -> {image}")
            return image, seg.with_suffix(".json")
    sys.exit("cpugpu-r1 kernel segment addresses did not settle")


def main():
    assert p4.APPLE.exists() and p4.sha256_file(p4.APPLE) == p4.APPLE_SHA, f"bad 26C60 apple KC: {p4.APPLE}"
    assert EFI_SRC.is_file(), f"Missing {EFI_SRC}"
    assert REF_STAGE.is_dir(), f"Missing reference stage {REF_STAGE}"

    OUT.mkdir(parents=True, exist_ok=True)
    # 0051 修改了 BCM2837.h（__ARM_RANGE_TLBI__=1），全量清 obj 可避免头变更漏编
    image, seg = link_kernel(relink_all_objs=True)

    # 强制确认三个新内核符号与原有符号都在内核里
    nm_out = sp.check_output(["llvm-nm", str(image)], text=True)
    for sym in ("ml_timebase_fast_trap", "x1e_range_tlbi_available", "x1e_mmap_large_align",
                "_sysctl__kern_hv_support", "_nullfs_vfsops"):
        assert sym in nm_out, f"MISSING required kernel symbol: {sym}"
    print("Verified kernel symbols: ml_timebase_fast_trap, x1e_range_tlbi_available, x1e_mmap_large_align, _sysctl__kern_hv_support, _nullfs_vfsops")

    p4.OUT = OUT
    p4.KEEP = [
        *p4.KEEP,
        "com.apple.iokit.IOBluetoothFamily",
        "com.apple.IOTextEncryptionFamily",
        "com.apple.security.AppleVPBootPolicy",
    ]
    p4.GOP_EXTRA_DEFINES = ["-DX1E_V4_ALLOW_DPU=1", "-DX1E_V4_ALLOW_PERF=1"]
    base_compile = p4.make_compiler()

    def compile_obj(src, dst, *args, extra_flags=(), **kwargs):
        ef = list(extra_flags)
        if pathlib.Path(src).name == "X1EEAN.cpp":
            ef.append("-DX1E_PUBLISH_IONVRAM=1")
        return base_compile(src, dst, *args, extra_flags=ef, **kwargs)

    manifests = p4.compile_natives(compile_obj)

    ean_o = OUT / "native/X1EEAN/X1EEAN.o"
    ean_strs = sp.check_output(["strings", str(ean_o)], text=True)
    assert "published IONVRAM resource" in ean_strs, "X1EEAN missing IONVRAM publish!"

    gop_o = OUT / "native/X1EGopDisplay/X1EGopDisplay.o"
    strs = sp.check_output(["strings", str(gop_o)], text=True)
    assert "DPU beam sync on" in strs
    assert "G4b Plan-A CB" in strs
    assert "V4 perf GOP mode active" in strs
    # PR 137 新计数字符串校验
    assert "slowmax=%u gaveup=%llu" in strs, "PR 137 strings missing from X1EGopDisplay.o!"
    for bad in ("x1e_hw_wdog", "[X1E-HW-WDOG]", "auto-disarming x1e_boot_wdog"):
        assert bad not in strs, f"GOP VIOLATION: forbidden string {bad!r}!"

    manifests.append(g1.compile_adreno_probe(compile_obj, OUT / "native"))
    svc_o = OUT / "native/X1EAdrenoProbe/X1EAdrenoService.o"
    svc_strs = sp.check_output(["strings", str(svc_o)], text=True)
    assert "X1EGpuManifestTooMany" in svc_strs and "X1EGpuManifestUnresolved" in svc_strs, \
        "PR 145 strings missing from X1EAdrenoService.o!"

    manifests.extend(w1.compile_wifi_kexts(compile_obj, OUT / "native"))
    manifests.append(bt.compile_bluetooth_kext(compile_obj, OUT / "native"))

    out = OUT / "kc-cpugpu-r1.macho"
    p4.build_kc(image, seg, manifests, out)
    have = set(p4.members(out.read_bytes()))
    ref_have = set(p4.members((REF_STAGE / "xnu-el2.macho").read_bytes()))
    assert have == ref_have, f"member mismatch: +{sorted(have-ref_have)} -{sorted(ref_have-have)}"
    print(f"Verified exact {len(have)} members (matches ios-mirror-r2 89 members)")

    got_native = {x for x in have if x.startswith("com.x1e.")}
    assert got_native == bt.ALLOWED_NATIVE, f"native mismatch: {sorted(got_native)}"
    bad = [x for x in have if x not in p4.ALLOWED_APPLE_DEP_LIBS and any(s in x for s in bt.FORBIDDEN_MEMBER_SUBSTRINGS)]
    assert not bad, f"FORBIDDEN hardware kexts in KC: {bad}"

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

    assert sha256_file(STAGE / "live.toml") == "2194978235d0235c1faec29e49e51a8dfbe80dad32a16b6782f140f22d1a86b9"
    assert (STAGE / "el2.toml").read_bytes() == (REF_STAGE / "el2.toml").read_bytes(), "el2.toml mismatch vs r2!"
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
    print("=== build/el2-cpugpu-r1/stage/manifest.txt ===")
    print(manifest.strip())


if __name__ == "__main__":
    main()
