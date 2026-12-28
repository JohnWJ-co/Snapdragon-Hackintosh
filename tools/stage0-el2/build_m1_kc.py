#!/usr/bin/env python3
"""Builds the M1 (~30 GiB outside-memory) EL2 kernel collection (macOS 27.3 / 26C60):
- Links fresh build/xnu-v4 kernel (with x1e_uvms dynamic alloc + x1e_vm_dev outside-memory support) into build/el2-m1/kernel-m1.macho
- 84 members = P4 (82) + WifiProbe + Wifi (STRICTLY NO GPU / Adreno kexts: single-variable M-line isolation!)
- Keeps P4 X1EGopDisplay (-DX1E_V4_MINIMAL_GOP=1 -DX1E_V4_MANUAL_WDOG=1 -DX1E_IOMFB_26C60=1)
- 8 GiB primary window ADT with /chosen/darwinboot-memory-outside + GpuAddon (paired with build/el2-m1/darwinboot-el2-m1.efi)
- Output isolated to build/el2-m1/.
"""
import importlib.util
import os
import pathlib
import shutil
import subprocess as sp
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
HERE = pathlib.Path(__file__).resolve().parent
OUT = ROOT / "build/el2-m1"


def load_mod(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


p3 = load_mod("build_p3_kc", HERE / "build_p3_kc.py")
p4 = load_mod("build_p4_kc", HERE / "build_p4_kc.py")
w1 = load_mod("build_wifi_kc", HERE / "build_wifi_kc.py")

ALLOWED_NATIVE = set(p4.ALLOWED_NATIVE) | {
    "com.x1e.driver.WifiProbe",
    "com.x1e.driver.Wifi",
}
FORBIDDEN_MEMBER_SUBSTRINGS = tuple(
    s for s in p4.FORBIDDEN_MEMBER_SUBSTRINGS
    if s not in ("Wifi", "WiFi", "Ath12k", "X1EWifi")
)


def link_m1_kernel():
    seg = OUT / "m1-segaddrs.sh"
    image = OUT / "kernel-m1.macho"
    plain = p3.TREE / "build/efi/kernel-x1e.macho"
    assert plain.exists(), f"Missing freshly built v4 kernel: {plain}"
    layout = lambda k: sp.run(
        [sys.executable, ROOT / "tools/stage1-kc/kc_layout_x1e.py", p3.DVM, p3.APPLE, k, "--write", seg],
        check=True, stdout=sp.PIPE, text=True,
    ).stdout
    first = image if image.exists() and image.stat().st_mtime > plain.stat().st_mtime else plain
    layout(first)
    for _ in range(3):
        before = seg.read_bytes()
        env = os.environ | {
            "X1E_KC_PROFILE": "26C60",
            "XNU_NATIVE_TRUST_CACHE": "1",
            "XNU_KC_SEGADDRS": sp.run(["bash", seg], check=True, stdout=sp.PIPE, text=True).stdout,
            "KERNEL_OUT": str(image),
        }
        with open(OUT / "m1-link.log", "w") as log:
            sp.run(["bash", p3.TREE / "tools/stage1-kernel/build-xnu-x1e.sh"], check=True, env=env, stdout=log, stderr=sp.STDOUT)
        layout(image)
        if seg.read_bytes() == before:
            print(f"26C60 M1 kernel linked & converged -> {image}")
            return image, seg.with_suffix(".json")
    sys.exit("M1 kernel segment addresses did not settle")


def main():
    assert p4.APPLE.exists() and p4.sha256_file(p4.APPLE) == p4.APPLE_SHA, f"bad 26C60 apple KC: {p4.APPLE}"
    OUT.mkdir(parents=True, exist_ok=True)
    image, seg = link_m1_kernel()

    p4.OUT = OUT
    p4.GOP_EXTRA_DEFINES = []
    compile_obj = p4.make_compiler()
    manifests = p4.compile_natives(compile_obj)
    manifests.extend(w1.compile_wifi_kexts(compile_obj, OUT / "native"))

    out = OUT / "kc-m1.macho"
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
        sys.exit(f"FORBIDDEN hardware kexts in M1 KC (must NOT contain GPU!): {bad}")

    if p4.K8K9_TC.exists():
        shutil.copyfile(p4.K8K9_TC, f"{out}.trustcache")
        print(f"copied 26C60 trustcache -> {out}.trustcache")

    src_addon = ROOT / "build/el2-g3/kc-g3.macho.gpuaddon"
    addon_path = pathlib.Path(f"{out}.gpuaddon")
    assert src_addon.is_file() and src_addon.stat().st_size > 8_000_000, f"missing {src_addon}"
    shutil.copyfile(src_addon, addon_path)

    sp.run([
        sys.executable, ROOT / "tools/stage1-kernel/build_x1e_adt.py",
        "--for-kc", "--no-ramdisk", "--addon", "--window-gib", "8",
        "--lp-sip0", "0x802", "--identity", "Mac17,11",
        "--output", f"{out}.adt",
    ], check=True)
    print(f"M1 (P4 + Wi-Fi, NO GPU, x1e_vm_dev outside-ready) KC + 8 GiB outside/addon ADT READY: {out}")


if __name__ == "__main__":
    main()
