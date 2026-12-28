#!/usr/bin/env python3
"""Builds the isolated V5 iOS-App + iPhone-Mirroring R2 EL2 kernel collection (89 members = R10 88 members
+ com.apple.security.AppleVPBootPolicy + X1EEAN IONVRAM resource publication + commpage APA/GPA PAuth/FPAC
+ /chosen secureboot-certificate-format/key-scheme + unblocked mobileactivationd)
strictly into build/el2-ios-mirror-r2/ and build/el2-ios-mirror-r2/stage/.
Never touches R1..R10, ios-mirror-r1, or any historical frozen package.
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
OUT = ROOT / "build/el2-ios-mirror-r2"
STAGE = OUT / "stage"
REF_STAGE = ROOT / "build/el2-ios-mirror-r1/stage"
R1_OUT = ROOT / "build/el2-ios-mirror-r1"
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


def patch_adt_chosen(adt_path: pathlib.Path, extra_props: list[tuple[str, bytes]]) -> None:
    """Parse ADT and append extra_props into /chosen without touching build_x1e_adt.py."""
    raw = adt_path.read_bytes()

    def parse(buf, o=0):
        n, kids = struct.unpack_from("<II", buf, o)
        o += 8
        props = []
        for _ in range(n):
            k, l = struct.unpack_from("<32sI", buf, o)
            sz = l & 0x7FFFFFFF
            props.append((k.rstrip(b"\x00").decode("ascii"), buf[o + 36 : o + 36 + sz], l & 0x80000000))
            o += 36 + ((sz + 3) & ~3)
        children = []
        for _ in range(kids):
            c, o = parse(buf, o)
            children.append(c)
        return [props, children], o

    def emit(node):
        props, children = node
        out = bytearray(struct.pack("<II", len(props), len(children)))
        for k, v, hi in props:
            kb = k.encode("ascii")
            assert len(kb) <= 31
            out += struct.pack("<32sI", kb, len(v) | hi)
            out += v + bytes((-len(v)) % 4)
        for c in children:
            out += emit(c)
        return bytes(out)

    tree, end = parse(raw, 0)
    assert end == len(raw)
    patched = False
    for child in tree[1]:
        names = [v for k, v, _ in child[0] if k == "name"]
        if names == [b"chosen\x00"]:
            existing = {k for k, _, _ in child[0]}
            for k, v in extra_props:
                if k not in existing:
                    child[0].append((k, v, 0))
            patched = True
            break
    assert patched, "failed to locate /chosen in ADT"
    adt_path.write_bytes(emit(tree))


def main():
    assert p4.APPLE.exists() and p4.sha256_file(p4.APPLE) == p4.APPLE_SHA, f"bad 26C60 apple KC: {p4.APPLE}"
    assert EFI_SRC.is_file(), f"Missing {EFI_SRC}"
    assert REF_STAGE.is_dir(), f"Missing reference stage {REF_STAGE}"

    r1_img = R1_OUT / "kernel-ios-mirror-r1.macho"
    r1_seg = R1_OUT / "ios-mirror-r1-segaddrs.json"
    assert r1_img.is_file() and r1_seg.is_file(), "Missing converged r1 kernel"

    OUT.mkdir(parents=True, exist_ok=True)
    image = OUT / "kernel-ios-mirror-r2.macho"
    seg = OUT / "ios-mirror-r2-segaddrs.json"
    shutil.copyfile(r1_img, image)
    shutil.copyfile(r1_seg, seg)
    print(f"Reused converged 26C60 r1 kernel (with 0049 APA/GPA + nullfs + hv_support) -> {image}")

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
    for bad in ("x1e_hw_wdog", "[X1E-HW-WDOG]", "auto-disarming x1e_boot_wdog"):
        assert bad not in strs, f"GOP VIOLATION: forbidden string {bad!r}!"

    manifests.append(g1.compile_adreno_probe(compile_obj, OUT / "native"))
    manifests.extend(w1.compile_wifi_kexts(compile_obj, OUT / "native"))
    manifests.append(bt.compile_bluetooth_kext(compile_obj, OUT / "native"))

    out = OUT / "kc-ios-mirror-r2.macho"
    p4.build_kc(image, seg, manifests, out)
    have = set(p4.members(out.read_bytes()))
    ref_have = set(p4.members((REF_STAGE / "xnu-el2.macho").read_bytes()))
    assert have == ref_have, f"member mismatch: +{sorted(have-ref_have)} -{sorted(ref_have-have)}"
    print(f"Verified exact {len(have)} members (89 members = R10 88 + AppleVPBootPolicy)")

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

    adt_path = pathlib.Path(f"{out}.adt")
    sp.run([
        sys.executable, ROOT / "tools/stage1-kernel/build_x1e_adt.py",
        "--for-kc", "--no-ramdisk", "--addon", "--window-gib", "8",
        "--lp-sip0", "0x802", "--identity", "Mac17,11",
        "--output", str(adt_path),
    ], check=True)
    patch_adt_chosen(adt_path, [
        ("secureboot-certificate-format", b"x509\x00"),
        ("secureboot-key-scheme", b"rsa4096\x00"),
    ])
    print(f"Patched isolated r2 ADT with secureboot-certificate-format/key-scheme ({adt_path.stat().st_size} B)")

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
    import tomllib
    cfg = tomllib.loads((STAGE / "el2.toml").read_text())
    el2_entry = [e for e in cfg["entry"] if e["id"] == cfg["boot"]["default"]][0]
    args_str = el2_entry["args"]
    assert len(args_str.encode()) < 1023, f"boot-args too long: {len(args_str.encode())}"
    assert "x1e-boot-wdog=300" in args_str and "x1e-gpu-preempt=0" in args_str and "x1e-awdl-dp=4" in args_str
    assert "/usr/libexec/mobileactivationd" not in args_str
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
    print("=== build/el2-ios-mirror-r2/stage/manifest.txt ===")
    print(manifest.strip())


if __name__ == "__main__":
    main()
