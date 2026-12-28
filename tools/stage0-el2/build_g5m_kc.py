#!/usr/bin/env python3
"""Builds the G5M combined EL2 kernel collection (~30 GiB outside memory + full native GPU + DPU zero-copy flip/90Hz + SCMI perf + Wi-Fi + /dev/x1evm):
- Uses the converged M1 v4 kernel (build/el2-m1/kernel-m1.macho: x1e_uvms dynamic alloc + x1e_vm_dev outside-memory support)
- Identical 85 members to G5c (P4 82 + WifiProbe + Wifi + AdrenoProbe)
- Compiles X1EGopDisplay with -DX1E_V4_ALLOW_DPU=1 -DX1E_V4_ALLOW_PERF=1 (keeping -DX1E_V4_MINIMAL_GOP=1 -DX1E_V4_MANUAL_WDOG=1 -DX1E_IOMFB_26C60=1)
- Pairs with build/el2-m1/darwinboot-el2-m1.efi (3ac9a593...) for ~29.73 GiB usable RAM (memory-outside=1)
- Output isolated to build/el2-g5m/ (never touches earlier frozen stages).
"""
import importlib.util
import pathlib
import shutil
import subprocess as sp
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
HERE = pathlib.Path(__file__).resolve().parent
OUT = ROOT / "build/el2-g5m"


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
}
FORBIDDEN_MEMBER_SUBSTRINGS = tuple(
    s for s in p4.FORBIDDEN_MEMBER_SUBSTRINGS
    if s not in ("Adreno", "GPU", "Wifi", "WiFi", "Ath12k", "X1EWifi")
)


def main():
    assert p4.APPLE.exists() and p4.sha256_file(p4.APPLE) == p4.APPLE_SHA, f"bad 26C60 apple KC: {p4.APPLE}"
    image = ROOT / "build/el2-m1/kernel-m1.macho"
    seg = ROOT / "build/el2-m1/m1-segaddrs.json"
    assert image.exists() and seg.exists(), f"Missing M1 converged kernel/segaddrs: {image}"

    OUT.mkdir(parents=True, exist_ok=True)
    p4.OUT = OUT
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
        assert bad not in strs, f"G5M X1EGopDisplay VIOLATION: forbidden string {bad!r}!"
    print("G5M-GOP asserts OK (DPU Plan-A/B + SCMI cpufreq/memlat/tsens; 0 GWDT / 0 auto-disarm)")

    manifests.append(g1.compile_adreno_probe(compile_obj, OUT / "native"))
    manifests.extend(w1.compile_wifi_kexts(compile_obj, OUT / "native"))

    out = OUT / "kc-g5m.macho"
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
        sys.exit(f"FORBIDDEN hardware kexts in G5M KC: {bad}")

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
    print(f"G5M (~30 GiB + Full GPU + DPU Zero-Copy + 90Hz + SCMI Perf + Wi-Fi + /dev/x1evm) KC READY: {out}")


if __name__ == "__main__":
    main()
