#!/usr/bin/env python3
"""Builds isolated P7-A test kernel collection (build/el2-p7a/kc-p7a.macho)
from build/xnu-v4 (with updated /dev/x1evm UNMAP/PROTECT/VCPU_REMOVE/VCPU_EXIT/DESTROY)
using the minimal 9-member Apple closure (no NVMe/desktop drivers needed for hvlib tests).
Never touches build/el2-e4, build/el2-p2-passed, build/el2-p3-passed, or build/el2-p4-passed.
"""
import importlib.util
import json
import os
import pathlib
import re
import struct
import subprocess as sp
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
TREE = ROOT / "build/xnu-v4"
WORK = TREE / "build/xnu-x1e/26C60"
OUT = ROOT / "build/el2-p7a"
DVM = pathlib.Path(os.environ.get("DVM_DIR", ROOT.parent / "xnulinux-dvm"))
APPLE = ROOT / "build/26C60/kc-26C60-vma2.bin"

KEEP = [
    "com.apple.security.AppleImage4",
    "com.apple.driver.AppleMobileFileIntegrity",
    "com.apple.security.sandbox",
    "com.apple.security.quarantine",
    "com.apple.AppleSystemPolicy",
    "com.apple.kec.pthread",
]


def link_kernel():
    seg = WORK / "p7a-segaddrs.sh"
    image = WORK / "kernel-p7a.macho"
    plain = WORK / "efi/kernel-x1e.macho"
    layout = lambda k: sp.run(
        [sys.executable, ROOT / "tools/stage1-kc/kc_layout_x1e.py", DVM, APPLE, k, "--write", seg],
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
        with open(WORK / "p7a-link.log", "w") as log:
            sp.run(["bash", TREE / "tools/stage1-kernel/build-xnu-x1e.sh"], check=True, env=env, stdout=log, stderr=sp.STDOUT)
        layout(image)
        if seg.read_bytes() == before:
            print(f"P7-A kernel linked & converged -> {image}")
            return image, seg.with_suffix(".json")
    sys.exit("segment addresses did not settle")


def page_shift_slot(kc):
    kernel = kc.macho("com.apple.kernel")
    amfi = kc.macho("com.apple.driver.AppleMobileFileIntegrity")
    targets = {v for n, _, sect, _, v in kc.symbols(kernel) if n == "_PAGE_SHIFT_CONST" and sect and v}
    c = next(s for s in amfi["segments"] if s["name"] == "__DATA_CONST")
    slots = [site for site, _, target, *_ in kc.chained_sites() if target in targets and c["va"] <= site < c["va"] + c["size"]]
    assert len(slots) == 1, slots
    return slots[0]


def build_kc(image, seg, out):
    spec = importlib.util.spec_from_file_location("kc_build", DVM / "scripts/kc-build.py")
    src = pathlib.Path(spec.origin).read_text()
    m = importlib.util.module_from_spec(spec)
    sys.modules["kc_build"] = m
    sys.path.insert(0, str(DVM / "scripts"))
    sys.dont_write_bytecode = True
    exec(compile(src[:src.rindex("\nmain()")], spec.origin, "exec"), m.__dict__)
    j = json.loads(seg.read_text())
    m.DATA_CONST_START = j["DATA_CONST_START"]
    m.DATA_START = j["DATA_START"]
    m.KEPT_POINTER_REBINDS = [(page_shift_slot(m.fileset_kc.Kernelcache(APPLE.read_bytes())), "_k27_amfi_page_shift")]
    orig_dumps = m.plistlib.dumps
    m.plistlib.dumps = lambda v, *a, **kw: re.sub(rb">\s+<", b"><", orig_dumps(v, *a, **kw))
    sys.argv = ["kc-build", str(APPLE), str(image), str(out), "--keep", *KEEP]
    m.main()
    sp.run([sys.executable, ROOT / "tools/stage1-kc/kc_fix_subtype.py", out], check=True)


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    image, seg = link_kernel()
    out = OUT / "kc-p7a.macho"
    build_kc(image, seg, out)
    # Build 8 GiB --el2 ADT (with RAM disk enabled)
    sp.run([
        sys.executable, ROOT / "tools/stage1-kernel/build_x1e_adt.py",
        "--el2", "--for-kc", "--window-gib", "8",
        "--lp-sip0", "0x802", "--identity", "Mac17,11",
        "--output", f"{out}.adt",
    ], check=True)
    print(f"P7-A KC READY: {out}")


if __name__ == "__main__":
    main()
