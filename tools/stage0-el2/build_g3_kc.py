#!/usr/bin/env python3
"""Builds the G3/G4 EL2 GPU + Wi-Fi kernel collection (macOS 27.3 / 26C60):
- Combines L1 P4 (82 members) + W1/W2 Wi-Fi (WifiProbe + Wifi w/ 128 independent GPL Ath12kWifi objs) + G1/G2 AdrenoProbe (85 members total)
- Keeps P4 X1EGopDisplay (-DX1E_V4_MINIMAL_GOP=1 -DX1E_V4_MANUAL_WDOG=1 -DX1E_IOMFB_26C60=1), X1ECpuMetal, X1EUsbXhci (SMMU 154->128)
- Includes G0 dual-gated non-ZAP secure exit (`X1EAdrenoSecureExit.hpp`) + `x1e-gpu-cp` gate
- Hard build-time assertions: NO Bluetooth, Camera, USB4/TBT, ADSP, CDSP/NPU, Audio hardware, SCSI/MassStorage drivers.
- Output isolated to build/el2-g3/ (never touches build/el2-p4/, build/el2-g1/, or build/el2-wifi/).
"""
import importlib.util
import pathlib
import shutil
import subprocess as sp
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
HERE = pathlib.Path(__file__).resolve().parent
OUT = ROOT / "build/el2-g3"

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
    image, seg = p4.WORK / "kernel-p3.macho", p4.WORK / "p3-segaddrs.json"
    assert image.exists() and seg.exists(), f"Missing P3 kernel/segaddrs: {image}"

    OUT.mkdir(parents=True, exist_ok=True)
    p4.OUT = OUT
    compile_obj = p4.make_compiler()
    manifests = p4.compile_natives(compile_obj)
    manifests.append(g1.compile_adreno_probe(compile_obj, OUT / "native"))
    manifests.extend(w1.compile_wifi_kexts(compile_obj, OUT / "native"))

    out = OUT / "kc-g3.macho"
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
        sys.exit(f"FORBIDDEN hardware kexts in G3 KC: {bad}")

    if p4.K8K9_TC.exists():
        shutil.copyfile(p4.K8K9_TC, f"{out}.trustcache")
        print(f"copied 26C60 trustcache -> {out}.trustcache")

    # Reuse the verified pure WCN7850 firmware .gpuaddon from build/el2-wifi/ (or regenerate cleanly)
    wifi_addon = ROOT / "build/el2-wifi/kc-wifi.macho.gpuaddon"
    addon_path = pathlib.Path(f"{out}.gpuaddon")
    if wifi_addon.is_file():
        shutil.copyfile(wifi_addon, addon_path)
    else:
        sp.run([
            sys.executable, "-I", str(ROOT / "tools/stage5-wifi/make-wifi-addon.py"),
            "--fw-dir", "/lib/firmware/ath12k/WCN7850/hw2.0",
            "--bt-fw-dir", "/nonexistent",
            "--bundle", "/nonexistent",
            "--join", "/nonexistent",
            str(addon_path),
        ], check=True)
    assert addon_path.is_file() and addon_path.stat().st_size > 8_000_000

    sp.run([
        sys.executable, ROOT / "tools/stage1-kernel/build_x1e_adt.py",
        "--for-kc", "--no-ramdisk", "--addon", "--window-gib", "8",
        "--lp-sip0", "0x802", "--identity", "Mac17,11",
        "--output", f"{out}.adt",
    ], check=True)
    print(f"G3/G4 (GPU+Wi-Fi) KC + 8 GiB outside/addon ADT + .gpuaddon READY: {out}")


if __name__ == "__main__":
    main()
