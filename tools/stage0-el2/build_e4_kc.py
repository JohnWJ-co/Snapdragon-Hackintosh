#!/usr/bin/env python3
"""Builds the kernel collection for step E4: our kernel plus the few Apple kexts that user space cannot start without. Local only; touches no device.
usage: build_e4_kc.py <el2|el1c|el1m> [--kc-only]      el2: build/xnu-el2, the EL2 kernel. el1c: build/xnu-el1c, the EL1 control kernel. el1m: build/xnu-el1m, the EL1 kernel for our own monitor (V1).
--kc-only takes the collection kernel of the last build.
Result: build/el2-e4/kc-<name>.macho and its .adt (4 GiB window, room for a RAM disk and a trust cache).
It contains no driver of ours and none of Apple's that could write to a disk; the member list is checked at the end.
The result holds Apple code from the local kernelcache: never distribute it."""
import importlib.util, json, os, pathlib, struct, subprocess as sp, sys
ROOT = pathlib.Path(__file__).resolve().parents[2]; DVM = pathlib.Path(os.environ.get("DVM_DIR", ROOT.parent / "xnulinux-dvm"))
APPLE = DVM / "out/kc/kc27.bin"; OUT = ROOT / "build/el2-e4"; KEEP = ["com.apple.kec.pthread", "com.apple.driver.AppleMobileFileIntegrity"]
# what the two need: threads, cryptography (TCP), code signing and entitlements (exec), and the libraries of these
ALLOWED = {"com.apple.kernel", "com.apple.kec.pthread", "com.apple.kec.corecrypto", "com.apple.driver.AppleMobileFileIntegrity", "com.apple.security.AppleImage4", "com.apple.security.Image4",
           "com.apple.kext.CoreTrust", "com.apple.iokit.IOCryptoAcceleratorFamily", "com.apple.iokit.CoreAnalyticsFamily"}

def kernel(tree, name, work):
    """Links the kernel at the addresses it gets inside the collection. The addresses depend on the segment sizes, so a second link follows if they moved."""
    seg, image = work / "e4-segaddrs.sh", work / "kernel-e4.macho"
    layout = lambda k: sp.run([sys.executable, ROOT / "tools/stage1-kc/kc_layout_x1e.py", DVM, APPLE, k, "--write", seg], check=True, stdout=sp.PIPE, text=True).stdout
    def link():
        env = os.environ | {"XNU_NATIVE_TRUST_CACHE": "1", "XNU_KC_SEGADDRS": sp.run(["bash", seg], check=True, stdout=sp.PIPE, text=True).stdout, "KERNEL_OUT": str(image)}
        with open(work / "e4-link.log", "w") as log: sp.run(["bash", tree / "tools/stage1-kernel/build-xnu-x1e.sh"], check=True, env=env, stdout=log, stderr=sp.STDOUT)
    plain = tree / "build/efi/kernel-x1e.macho"; first = image if image.exists() and image.stat().st_mtime > plain.stat().st_mtime else plain   # a layout from before a change of size makes the linker abort; layout(first)
    for _ in range(3):
        before = seg.read_bytes(); link(); layout(image)
        if seg.read_bytes() == before: return image, seg.with_suffix(".json")
    sys.exit("the segment addresses do not settle")

def page_shift_slot(kc):
    """AMFI refers to Apple's PAGE_SHIFT_CONST (14); our kernel has its own variable for AMFI, because it runs with 4 KiB pages."""
    kernel, amfi = kc.macho("com.apple.kernel"), kc.macho("com.apple.driver.AppleMobileFileIntegrity")
    targets = {v for n, _, sect, _, v in kc.symbols(kernel) if n == "_PAGE_SHIFT_CONST" and sect and v}; c = next(s for s in amfi["segments"] if s["name"] == "__DATA_CONST")
    slots = [site for site, _, target, *_ in kc.chained_sites() if target in targets and c["va"] <= site < c["va"] + c["size"]]; assert len(slots) == 1, slots
    return slots[0]

def start_amfi(fileset_kc):
    """AMFI registers itself only when somebody calls its amfi_register_mac_policy(); in Apple's collection that is the sandbox, which would bring in the storage family.
    AMFI's own start routine calls the function in __realmain, which Apple leaves empty: the collection gets one more pointer there."""
    original, name = fileset_kc.Kernelcache.chained_sites, "com.apple.driver.AppleMobileFileIntegrity"
    def sites(kc):
        here = {n: v for n, _, sect, _, v in kc.symbols(kc.macho(name)) if sect}; site, extra = here["__realmain"], here["_amfi_register_mac_policy"]
        for entry in original(kc): assert entry[0] != site, "AMFI has a start function of its own"; yield entry
        yield site, 0, extra, True, 0xe4fe, False, 0   # how every kext's start routine authenticates this pointer (key IA)
    fileset_kc.Kernelcache.chained_sites = sites

def collection(image, seg, out):
    spec = importlib.util.spec_from_file_location("kc_build", DVM / "scripts/kc-build.py"); src = pathlib.Path(spec.origin).read_text(); m = importlib.util.module_from_spec(spec)
    sys.modules["kc_build"] = m; sys.path.insert(0, str(DVM / "scripts")); sys.dont_write_bytecode = True
    exec(compile(src[:src.rindex("\nmain()")], spec.origin, "exec"), m.__dict__)
    j = json.loads(seg.read_text()); m.DATA_CONST_START, m.DATA_START, m.KEPT_POINTER_REBINDS = j["DATA_CONST_START"], j["DATA_START"], [(page_shift_slot(m.fileset_kc.Kernelcache(APPLE.read_bytes())), "_k27_amfi_page_shift")]
    start_amfi(m.fileset_kc)
    sys.argv = ["kc-build", str(APPLE), str(image), str(out), "--keep", *KEEP]; m.main()
    sp.run([sys.executable, ROOT / "tools/stage1-kc/kc_fix_subtype.py", out], check=True)

def members(d):
    n, off, names = struct.unpack_from("<I", d, 16)[0], 32, []
    for _ in range(n):
        cmd, size = struct.unpack_from("<II", d, off)
        if cmd == 0x80000035: s = struct.unpack_from("<I", d, off + 24)[0]; names.append(d[off + s:off + size].split(b"\0")[0].decode())
        off += size
    return names

def main():
    name = sys.argv[1]; tree = ROOT / f"build/xnu-{name}"; work = tree / "build/xnu-x1e"; OUT.mkdir(parents=True, exist_ok=True); out = OUT / f"kc-{name}.macho"
    if "--kc-only" in sys.argv: image, seg = work / "kernel-e4.macho", work / "e4-segaddrs.json"
    else: image, seg = kernel(tree, name, work)
    collection(image, seg, out); have = members(out.read_bytes()); print("members:", *have)
    if not set(have) <= ALLOWED: sys.exit(f"unexpected members: {set(have) - ALLOWED}")
    sp.run([sys.executable, ROOT / "tools/stage1-kernel/build_x1e_adt.py", "--el2", "--for-kc", "--window-gib", "4", "--output", f"{out}.adt"], check=True)

if __name__ == "__main__": main()
