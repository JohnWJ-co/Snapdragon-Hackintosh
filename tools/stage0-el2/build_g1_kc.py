#!/usr/bin/env python3
"""Builds the G1 (and G2/G3) EL2 GPU kernel collection (macOS 27.3 / 26C60):
- Strictly adds ONE native kext (`com.x1e.driver.AdrenoProbe`) on top of the L1-passed P4 KC (83 members total)
- Includes G0 dual-gated non-ZAP secure exit (`X1EAdrenoSecureExit.hpp`), `x1e-gpu-cp` gate, and GR1 CBAR/CBA2R read-only probe
- Keeps P4 X1EGopDisplay (-DX1E_V4_MINIMAL_GOP=1 -DX1E_V4_MANUAL_WDOG=1 -DX1E_IOMFB_26C60=1), X1ECpuMetal, X1EUsbXhci (SMMU 154->128)
- Hard build-time assertions: NO Wi-Fi, Bluetooth, Camera, USB4/TBT, ADSP, CDSP/NPU, Audio hardware, SCSI/MassStorage drivers.
- Firmware blobs are read from local /lib/firmware/qcom/ at build time into git-ignored build/el2-g1/ (never committed).
- Output isolated to build/el2-g1/ (never touches build/el2-p4/ or build/el2-p4-smmu154/).
"""
import importlib.util
import json
import pathlib
import shutil
import subprocess as sp
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
HERE = pathlib.Path(__file__).resolve().parent
OUT = ROOT / "build/el2-g1"

spec = importlib.util.spec_from_file_location("build_p4_kc", HERE / "build_p4_kc.py")
p4 = importlib.util.module_from_spec(spec)
spec.loader.exec_module(p4)

ALLOWED_NATIVE = set(p4.ALLOWED_NATIVE) | {"com.x1e.driver.AdrenoProbe"}
FORBIDDEN_MEMBER_SUBSTRINGS = tuple(
    s for s in p4.FORBIDDEN_MEMBER_SUBSTRINGS if s not in ("Adreno", "GPU")
)

FW_SPECS = [
    ("x1e_gmu_fw", pathlib.Path("/lib/firmware/qcom/gen70500_gmu.bin")),
    ("x1e_sqe_fw", pathlib.Path("/lib/firmware/qcom/gen70500_sqe.fw")),
    ("x1e_zap_fw", pathlib.Path("/lib/firmware/qcom/x1e80100/LENOVO/83ED/qcdxkmsuc8380.mbn")),
]


def emit_gpu_fw_c(out_c: pathlib.Path):
    parts = ["#include <stdint.h>\n"]
    for sym, fpath in FW_SPECS:
        assert fpath.is_file(), f"Missing local firmware blob: {fpath}"
        raw = fpath.read_bytes()
        assert len(raw) > 0, f"Empty firmware blob: {fpath}"
        parts.append(f"const uint32_t {sym}_size = {len(raw)}u;\n")
        parts.append(f"const uint8_t {sym}[] = {{\n")
        for i in range(0, len(raw), 16):
            chunk = raw[i:i + 16]
            parts.append("  " + ",".join(f"0x{b:02x}" for b in chunk) + ",\n")
        parts.append("};\n")
    out_c.write_text("".join(parts))


def compile_adreno_probe(compile_obj, nroot: pathlib.Path) -> pathlib.Path:
    gdir = p4.TREE / "tools/stage1-kc/native-gpu"
    d = nroot / "X1EAdrenoProbe"
    d.mkdir(parents=True, exist_ok=True)
    fw_c = d / "gen70500_fw_blobs.c"
    emit_gpu_fw_c(fw_c)

    objs = []
    for src_name in ("X1EAdrenoProbe.cpp", "X1EAdrenoGmu.cpp", "X1EAdrenoCp.cpp", "X1EAdrenoService.cpp"):
        obj = d / (pathlib.Path(src_name).stem + ".o")
        compile_obj(gdir / src_name, obj, extra_flags=["-I", str(gdir)])
        objs.append(obj)
    fw_obj = d / "gen70500_fw_blobs.o"
    compile_obj(fw_c, fw_obj, is_c=True)
    objs.append(fw_obj)

    # Verify G0 non-ZAP strings & symbols exist in X1EAdrenoCp.o
    cp_strs = sp.check_output(["strings", str(d / "X1EAdrenoCp.o")], text=True)
    for req in ("no-ZAP[%s]: RBBM_SECVID_TRUST_CNTL(0x0F400)", "x1e-monitor"):
        if req not in cp_strs:
            sys.exit(f"G0 VIOLATION: expected string '{req}' missing from X1EAdrenoCp.o")
    gmu_strs = sp.check_output(["strings", str(d / "X1EAdrenoGmu.o")], text=True)
    if "G2 stop-before-CP active" not in gmu_strs:
        sys.exit("G0 VIOLATION: x1e-gpu-cp gate missing from X1EAdrenoGmu.o")
    print("G0-GPU asserts OK (dual-gated non-ZAP exit + x1e-gpu-cp gate present)")

    oj = d / "objects.json"
    oj.write_text(json.dumps([str(o) for o in objs], indent=2) + "\n")
    mp = d / "X1EAdrenoProbe.json"
    mp.write_text(json.dumps({
        "name": "X1EAdrenoProbe",
        "bundle": "com.x1e.driver.AdrenoProbe",
        "version": "1.0.0",
        "objects": str(oj),
        "start": "_x1e_adreno_probe_start",
        "stop": "_x1e_adreno_probe_stop",
        "libraries": {
            "com.apple.kpi.bsd": "18.0.0",
            "com.apple.kpi.iokit": "18.0.0",
            "com.apple.kpi.libkern": "18.0.0",
            "com.apple.kpi.mach": "18.0.0",
            "com.apple.kpi.private": "18.0.0",
            "com.apple.kpi.unsupported": "18.0.0",
        },
        "personalities": {
            "X1EAdrenoProbe": {
                "CFBundleIdentifier": "com.x1e.driver.AdrenoProbe",
                "IOClass": "X1EAdrenoProbe",
                "IOProviderClass": "IOResources",
                "IOResourceMatch": "IOBSD",
                "IOMatchCategory": "X1EAdrenoProbe",
            }
        },
    }, indent=2) + "\n")
    return mp


def main():
    assert p4.APPLE.exists() and p4.sha256_file(p4.APPLE) == p4.APPLE_SHA, f"bad 26C60 apple KC: {p4.APPLE}"
    image, seg = p4.WORK / "kernel-p3.macho", p4.WORK / "p3-segaddrs.json"
    assert image.exists() and seg.exists(), f"Missing P3 kernel/segaddrs: {image}"

    OUT.mkdir(parents=True, exist_ok=True)
    # Redirect p4.OUT to build/el2-g1 so build/el2-p4 is NEVER touched
    p4.OUT = OUT
    compile_obj = p4.make_compiler()
    manifests = p4.compile_natives(compile_obj)
    manifests.append(compile_adreno_probe(compile_obj, OUT / "native"))

    out = OUT / "kc-g1.macho"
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
        sys.exit(f"FORBIDDEN hardware kexts in G1 KC: {bad}")

    if p4.K8K9_TC.exists():
        shutil.copyfile(p4.K8K9_TC, f"{out}.trustcache")
        print(f"copied 26C60 trustcache -> {out}.trustcache")
    sp.run([
        sys.executable, ROOT / "tools/stage1-kernel/build_x1e_adt.py",
        "--el2", "--for-kc", "--no-ramdisk", "--window-gib", "8",
        "--lp-sip0", "0x802", "--identity", "Mac17,11",
        "--output", f"{out}.adt",
    ], check=True)
    print(f"G1 KC + 8 GiB --el2 ADT READY: {out}")


if __name__ == "__main__":
    main()
