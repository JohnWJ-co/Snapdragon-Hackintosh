#!/usr/bin/env python3
"""Builds the isolated V5 CPU/GPU T5 EL2 kernel collection:
- Reuses build/el2-cpugpu-r1/kernel-cpugpu-r1.macho (no kernel changes).
- Recompiles native drivers with X1ECursorBoostPolicy.h integrated into X1EGopDisplay.cpp
  (only real cursor x/y/visibility changes call x1eNoteUserInteraction(); exports X1ECursorBoost).
- Keeps SnapI2CHID/bus.cpp untouched.
- Strictly preserves 89 members, el2.toml & live.toml byte-for-byte vs r2.
- Output isolated to build/el2-cpugpu-t5/ and build/el2-cpugpu-t5/stage/.
"""
import hashlib
import importlib.util
import pathlib
import shutil
import struct
import subprocess as sp
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
HERE = pathlib.Path(__file__).resolve().parent
OUT = ROOT / "build/el2-cpugpu-t5"
STAGE = OUT / "stage"
R1_OUT = ROOT / "build/el2-cpugpu-r1"
REF_STAGE = ROOT / "build/el2-ios-mirror-r2/stage"
EFI_SRC = ROOT / "build/el2-orb-awdl/darwinboot-el2-m1-p7b.efi"


def load_mod(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


p4 = load_mod("build_p4_kc", HERE / "build_p4_kc.py")
g1 = load_mod("build_g1_kc", HERE / "build_g1_kc.py")
w1 = load_mod("build_wifi_kc", HERE / "build_wifi_kc.py")
bt = load_mod("build_bt_kc", HERE / "build_bt_kc.py")
r2 = load_mod("build_v5_ios_mirror_r2_kc", HERE / "build_v5_ios_mirror_r2_kc.py")


def sha256_file(p: pathlib.Path) -> str:
    return hashlib.sha256(p.read_bytes()).hexdigest()


def main():
    image = R1_OUT / "kernel-cpugpu-r1.macho"
    seg = R1_OUT / "cpugpu-r1-segaddrs.json"
    assert image.is_file() and seg.is_file(), "Missing r1 kernel artifacts!"
    assert p4.APPLE.exists() and p4.sha256_file(p4.APPLE) == p4.APPLE_SHA
    assert EFI_SRC.is_file() and REF_STAGE.is_dir()

    OUT.mkdir(parents=True, exist_ok=True)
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

    gop_o = OUT / "native/X1EGopDisplay/X1EGopDisplay.o"
    strs = sp.check_output(["strings", str(gop_o)], text=True)
    assert "X1ECursorBoost" in strs and "paramReal=%llu paramSkip=%llu" in strs, "T5 cursor boost strings missing!"
    assert "slowmax=%u gaveup=%llu" in strs, "PR 137 strings missing!"
    for bad in ("x1e_hw_wdog", "[X1E-HW-WDOG]", "auto-disarming x1e_boot_wdog"):
        assert bad not in strs, f"GOP VIOLATION: forbidden string {bad!r}!"

    manifests.append(g1.compile_adreno_probe(compile_obj, OUT / "native"))
    manifests.extend(w1.compile_wifi_kexts(compile_obj, OUT / "native"))
    manifests.append(bt.compile_bluetooth_kext(compile_obj, OUT / "native"))

    out = OUT / "kc-cpugpu-t5.macho"
    p4.build_kc(image, seg, manifests, out)
    have = set(p4.members(out.read_bytes()))
    ref_have = set(p4.members((REF_STAGE / "xnu-el2.macho").read_bytes()))
    assert have == ref_have, f"member mismatch: +{sorted(have-ref_have)} -{sorted(ref_have-have)}"
    print(f"Verified exact {len(have)} members")

    got_native = {x for x in have if x.startswith("com.x1e.")}
    assert got_native == bt.ALLOWED_NATIVE, f"native mismatch: {sorted(got_native)}"

    shutil.copyfile(R1_OUT / "kc-cpugpu-r1.macho.trustcache", f"{out}.trustcache")
    shutil.copyfile(R1_OUT / "kc-cpugpu-r1.macho.gpuaddon", f"{out}.gpuaddon")
    shutil.copyfile(R1_OUT / "kc-cpugpu-r1.macho.adt", f"{out}.adt")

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
    print("=== build/el2-cpugpu-t5/stage/manifest.txt ===")
    print(manifest.strip())


if __name__ == "__main__":
    main()
