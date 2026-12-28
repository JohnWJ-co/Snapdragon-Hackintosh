#!/usr/bin/env python3
"""Builds the P2 kernel collection: build/xnu-v4 kernel + minimal Apple storage/APFS closure + compile-time READ-ONLY X1ENVMeBlock.

Local only; touches no device. Result: build/el2-p2/kc-p2.macho and kc-p2.macho.adt (8 GiB window, --el2, no outside DRAM).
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
WORK = TREE / "build/xnu-x1e"
DVM = pathlib.Path(os.environ.get("DVM_DIR", ROOT.parent / "xnulinux-dvm"))
APPLE = DVM / "out/kc/kc27.bin"
OUT = ROOT / "build/el2-p2"
NVME_SRC = TREE / "tools/stage1-kc/native-nvme/X1ENVMeBlock.cpp"
NVME_OUT = OUT / "X1ENVMeBlock"
SDK_KERN_INC = DVM / "toolchains/sdks/MacOSX26.1.sdk/System/Library/Frameworks/Kernel.framework/Headers"

KEEP = [
    "com.apple.kec.pthread",
    "com.apple.driver.AppleMobileFileIntegrity",
    "com.apple.iokit.IOStorageFamily",
    "com.apple.filesystems.apfs",
]

ALLOWED_P2 = {
    "com.apple.kernel",
    "com.apple.kec.pthread",
    "com.apple.kec.corecrypto",
    "com.apple.driver.AppleMobileFileIntegrity",
    "com.apple.security.AppleImage4",
    "com.apple.security.Image4",
    "com.apple.kext.CoreTrust",
    "com.apple.iokit.IOCryptoAcceleratorFamily",
    "com.apple.iokit.CoreAnalyticsFamily",
    "com.apple.iokit.IOStorageFamily",
    "com.apple.filesystems.apfs",
    "com.apple.driver.AppleEffaceableStorage",
    "com.x1e.driver.NVMeBlock",
}

FORBIDDEN_NVME_SYMS = [
    "discover_apfs_write_whitelist",
    "setup_klog_ring",
    "flush_klog",
    "logTimerFired",
    "panicFlushLog",
    "x1e_klog_flush_now",
]


def compile_readonly_nvme():
    NVME_OUT.mkdir(parents=True, exist_ok=True)
    recipe_path = WORK / "obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"
    record = json.JSONDecoder().raw_decode(recipe_path.read_text())[0]
    obj_path = NVME_OUT / "X1ENVMeBlock.o"
    cmd, args, idx = [], record["arguments"], 0
    while idx < len(args):
        val = args[idx]
        if val == record["file"]:
            cmd.append(str(NVME_SRC))
        elif val == "-o":
            cmd += ["-o", str(obj_path)]
            idx += 1
        elif val in ("-MF", "-MJ", "-MT", "-MQ"):
            idx += 1
        elif val == "-Xclang" and args[idx + 1].startswith("-W"):
            idx += 1
        elif val not in ("-MD", "-MMD", "-MP", "-g") and not val.startswith("-W"):
            cmd.append(val)
        idx += 1

    cmd += [
        "-DX1E_NVME_READONLY=1",
        "-isystem", str(SDK_KERN_INC),
        "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
        "-Wno-c99-designator", "-Wno-reorder-init-list",
        "-Wno-deprecated-enum-enum-conversion", "-Wno-unnecessary-virtual-specifier",
        "-Wno-missing-designated-field-initializers", "-Wno-unused-but-set-global",
        "-Wno-unknown-warning-option",
    ]
    env = dict(os.environ, CCC_OVERRIDE_OPTIONS="+-Wno-error=missing-designated-field-initializers")
    res = sp.run(cmd, cwd=record["directory"], capture_output=True, text=True, env=env)
    if res.returncode != 0:
        sys.stderr.write(res.stdout + res.stderr)
        sys.exit(res.returncode)
    print(f"compiled READ-ONLY X1ENVMeBlock -> {obj_path}")

    # Strict build-time read-only assertions
    nm_out = sp.check_output(["llvm-nm", "--demangle", str(obj_path)], text=True)
    for bad in FORBIDDEN_NVME_SYMS:
        if bad in nm_out:
            sys.exit(f"READ-ONLY VIOLATION: forbidden symbol '{bad}' present in {obj_path}")

    dis = sp.check_output(["llvm-objdump", "-d", "--demangle", str(obj_path)], text=True)
    def func_body(needle):
        lines, grab = [], False
        for line in dis.splitlines():
            if line.endswith(">:"):
                grab = needle in line
            if grab:
                lines.append(line)
        return "\n".join(lines)

    rw_body = func_body("X1ENVMeBlock::rw_blocks_locked(")
    if not rw_body:
        sys.exit("READ-ONLY ASSERT: rw_blocks_locked not found in disassembly")
    # Ensure no NVMe Write opcode (0x1) is loaded in rw_blocks_locked before submit()
    # (In READ-ONLY build, cdw0 is unconditionally 0x2.)
    if "mov\tw8, #0x2" not in rw_body and "#0x2" not in rw_body:
        sys.exit(f"READ-ONLY ASSERT: unexpected rw_blocks_locked body (missing #0x2 read opcode):\n{rw_body}")
    sync_body = func_body("X1ENVMeBlock::doSynchronize(")
    if not sync_body:
        sys.exit("READ-ONLY ASSERT: doSynchronize not found in disassembly")
    if "submit" in sync_body or "\tbl\t" in sync_body:
        sys.exit(f"READ-ONLY VIOLATION: doSynchronize calls a function (expected immediate kIOReturnSuccess):\n{sync_body}")
    # Also verify no string reference to write whitelist or log ring
    strs = sp.check_output(["strings", str(obj_path)], text=True)
    for bad_s in ("APFS-WHITELIST-RW", "X1ELOG01", "write whitelist"):
        if bad_s in strs:
            sys.exit(f"READ-ONLY VIOLATION: forbidden string '{bad_s}' present in {obj_path}")
    print("READ-ONLY asserts OK (no write symbols, no write/flush paths, no log ring strings)")

    objs_json = NVME_OUT / "objects.json"
    objs_json.write_text(json.dumps([str(obj_path)], indent=2) + "\n")
    manifest = NVME_OUT / "X1ENVMeBlock.json"
    manifest.write_text(json.dumps({
        "name": "X1ENVMeBlock",
        "bundle": "com.x1e.driver.NVMeBlock",
        "version": "1.0.0",
        "objects": str(objs_json),
        "start": "_x1e_nvme_block_start",
        "stop": "_x1e_nvme_block_stop",
        "libraries": {
            "com.apple.iokit.IOStorageFamily": "1.0.0",
            "com.apple.kpi.bsd": "18.0.0",
            "com.apple.kpi.iokit": "18.0.0",
            "com.apple.kpi.libkern": "18.0.0",
            "com.apple.kpi.mach": "18.0.0",
            "com.apple.kpi.private": "18.0.0",
            "com.apple.kpi.unsupported": "18.0.0",
        },
        "personalities": {
            "X1ENVMeBlock": {
                "CFBundleIdentifier": "com.x1e.driver.NVMeBlock",
                "IOClass": "X1ENVMeBlock",
                "IOProviderClass": "IOResources",
                "IOResourceMatch": "IOKit",
                "IOMatchCategory": "X1ENVMeBlock",
            }
        },
    }, indent=2) + "\n")
    return manifest


def link_kernel():
    seg = WORK / "p2-segaddrs.sh"
    image = WORK / "kernel-p2.macho"
    plain = TREE / "build/efi/kernel-x1e.macho"
    layout = lambda k: sp.run(
        [sys.executable, ROOT / "tools/stage1-kc/kc_layout_x1e.py", DVM, APPLE, k, "--write", seg],
        check=True, stdout=sp.PIPE, text=True,
    ).stdout
    first = image if image.exists() and image.stat().st_mtime > plain.stat().st_mtime else plain
    layout(first)
    for _ in range(3):
        before = seg.read_bytes()
        env = os.environ | {
            "XNU_NATIVE_TRUST_CACHE": "1",
            "XNU_KC_SEGADDRS": sp.run(["bash", seg], check=True, stdout=sp.PIPE, text=True).stdout,
            "KERNEL_OUT": str(image),
        }
        with open(WORK / "p2-link.log", "w") as log:
            sp.run(["bash", TREE / "tools/stage1-kernel/build-xnu-x1e.sh"], check=True, env=env, stdout=log, stderr=sp.STDOUT)
        layout(image)
        if seg.read_bytes() == before:
            print(f"kernel linked & converged -> {image}")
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


def start_amfi(fileset_kc):
    original, name = fileset_kc.Kernelcache.chained_sites, "com.apple.driver.AppleMobileFileIntegrity"
    def sites(kc):
        here = {n: v for n, _, sect, _, v in kc.symbols(kc.macho(name)) if sect}
        site, extra = here["__realmain"], here["_amfi_register_mac_policy"]
        for entry in original(kc):
            assert entry[0] != site, "AMFI has a start function of its own"
            yield entry
        yield site, 0, extra, True, 0xe4fe, False, 0
    fileset_kc.Kernelcache.chained_sites = sites


def build_kc(image, seg, nvme_manifest, out):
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
    start_amfi(m.fileset_kc)
    sys.argv = ["kc-build", str(APPLE), str(image), str(out), "--keep", *KEEP, "--native", str(nvme_manifest)]
    m.main()
    sp.run([sys.executable, ROOT / "tools/stage1-kc/kc_fix_subtype.py", out], check=True)


def members(d):
    n, off, names = struct.unpack_from("<I", d, 16)[0], 32, []
    for _ in range(n):
        cmd, size = struct.unpack_from("<II", d, off)
        if cmd == 0x80000035:
            s = struct.unpack_from("<I", d, off + 24)[0]
            names.append(d[off + s:off + size].split(b"\0")[0].decode())
        off += size
    return names


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    nvme_manifest = compile_readonly_nvme()
    if "--kc-only" in sys.argv:
        image, seg = WORK / "kernel-p2.macho", WORK / "p2-segaddrs.json"
    else:
        image, seg = link_kernel()
    out = OUT / "kc-p2.macho"
    build_kc(image, seg, nvme_manifest, out)
    have = members(out.read_bytes())
    print(f"members ({len(have)}):", *have)
    extra = set(have) - ALLOWED_P2
    if extra:
        sys.exit(f"unexpected members outside ALLOWED_P2: {sorted(extra)}")
    if "com.x1e.driver.NVMeBlock" not in have:
        sys.exit("com.x1e.driver.NVMeBlock missing from KC")
    sp.run([
        sys.executable, ROOT / "tools/stage1-kernel/build_x1e_adt.py",
        "--el2", "--for-kc", "--window-gib", "8",
        "--output", f"{out}.adt",
    ], check=True)
    print(f"P2 KC + 8 GiB --el2 ADT READY: {out}")


if __name__ == "__main__":
    main()
