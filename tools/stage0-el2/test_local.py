#!/usr/bin/env python3
"""Checks E1a, E1b and the start of the E2 kernel on this machine: no reboot, no root, about 30 s. Uses the staged files if make_stage.py has run.
--monitor runs the V1 monitor unchanged and broken in six ways, in QEMU (needs build_e4_kc.py el1m). --vm runs V2's virtual machines, unchanged and with one instruction of the monitor missing. --disk checks when the log on the SSD may be written (V1). -v prints every run; --full runs both menu entries unchanged, with the real durations (E1a 2.5 minutes, E1b and E2 1.5, E4 5); from E2 on in QEMU. Screens are kept in build/el2-e1a/screens.
Not covered here: the real switch to EL2, caches, alignment faults with the MMU off, the target's register values."""
import concurrent.futures as cf, hashlib, os, pathlib, re, shutil, struct, subprocess as sp, sys, tempfile, time
HERE = pathlib.Path(__file__).resolve().parent; ROOT = HERE.parents[1]
OUT, STAGE, E0A = ROOT / "build/el2-e1a", ROOT / "build/el2-e1a-stage", ROOT / "build/el2-e0a-stage"
W = pathlib.Path(tempfile.mkdtemp(prefix="e1a-test-")); SHOTS = OUT / "screens"; SHOTS.mkdir(exist_ok=True)
STAGED = (STAGE / "manifest.txt").exists()
if "--build" in sys.argv: STAGED = False               # test the build folder, not the staged files
EFI = STAGE / "darwinboot-el2.efi" if STAGED else ROOT / "build/el2-efi/darwinboot-el2.efi"
FILES = STAGE if STAGED else OUT
K = r"\EFI\UniXNU\EL2B\probe.macho"; FAST = "probe-seconds=2 probe-hold=1"

def colours(ppm):
    """How many pixels of each colour the run left on the screen."""
    d = ppm.read_bytes(); d = d[d.index(b"255\n") + 4:]; n = {}
    for i in range(0, len(d), 3 * 97): n[d[i:i + 3]] = n.get(d[i:i + 3], 0) + 1
    return n

GREEN, RED, PANEL, BLOCK = b"\x40\xff\x40", b"\xff\x40\x40", b"\x60\x00\x00", b"\xff\x00\x00"

def run(name, args, level, want, show=(), hide=(), code=0, folder=None, **env):
    shot = W / (name.replace(" ", "-") + ".ppm")
    r = sp.run([W / "harness", EFI, folder or FILES, args, str(level), shot], text=True, errors="replace", stdout=sp.PIPE, stderr=sp.STDOUT, env=os.environ | env, timeout=400)
    seen = colours(shot) if shot.exists() else {}
    ok = r.returncode == code and all(w in r.stdout for w in want) and all(seen.get(c, 0) > 20 for c in show) and not any(seen.get(c, 0) for c in hide)
    if shot.exists(): sp.run(["magick", shot, "-resize", "50%", SHOTS / (shot.stem + ".png")], check=True); shot.unlink()
    return f"loader+probe: {name}", ok, r.stdout + f"\nexit {r.returncode}, colours {({k.hex(): v for k, v in seen.items() if v > 20})}"

def folder(name, *files):
    d = W / name; d.mkdir()
    for f in files: shutil.copyfile(FILES / f, d / f)
    return d

def switch(name, dtb, status, want, reject=(), **env):
    """el2boot.efi with the options the menu gives it: does the loader get its own part, unchanged?"""
    args = (OUT / "args-el2.txt").read_text()
    r = sp.run([W / "fake_uefi", STAGE / "el2boot.efi", args, r"\EFI\UniXNU\EL2B\tcblaunch-1.exe", STAGE / "tcblaunch-1.exe", status, *dtb],
               text=True, errors="replace", stdout=sp.PIPE, stderr=sp.STDOUT, env=os.environ | env, timeout=60).stdout
    return f"el2boot: {name}", all(w in r for w in want) and not any(w in r for w in reject), r

V1 = STAGED and "x1e-monitor=1" in (OUT / "args-el2.txt").read_text()       # then the staged kernel runs in EL1 on our monitor; the EL2 kernel of the last build is still checked
V2 = V1 and "x1e-vm=" in (OUT / "args-el2.txt").read_text()                 # and that kernel runs virtual machines
V3A = V1 and "x1e-vmm=1" in (OUT / "args-el2.txt").read_text()
V3B = V1 and "x1e-vmm=2" in (OUT / "args-el2.txt").read_text()
V3C = V1 and "x1e-vmm=3" in (OUT / "args-el2.txt").read_text()
V3D1 = V1 and "x1e-vmm=4" in (OUT / "args-el2.txt").read_text()
V3D2 = V1 and "x1e-vmm=5" in (OUT / "args-el2.txt").read_text()
V3D3 = V1 and "x1e-vmm=6" in (OUT / "args-el2.txt").read_text()
V3D4 = V1 and "x1e-vmm=7" in (OUT / "args-el2.txt").read_text()
P1SOAK = V1 and "x1e-vmm=8" in (OUT / "args-el2.txt").read_text()
# The kernel under test: what is staged. For E4 that is a collection; its kernel's symbols are in the file that build_e4_kc.py linked.
KC = STAGED and (STAGE / "ramdisk.img").exists(); XNU = ROOT / "build/el2-e4/kc-el2.macho" if V1 else STAGE / "xnu-el2.macho" if KC else ROOT / "build/xnu-el2/build/efi/kernel-x1e.macho"; SYMBOLS = ROOT / "build/xnu-el2/build/xnu-x1e/kernel-e4.macho" if KC else XNU
XARGS = r"\xnu.macho - -v vc-text=1 cpus=1 x1e-el2=1 x1e-reset-after=45 x1e-panic-wait=20 debug=0x14e"

def kernel_code(d):
    """Where the kernel's own code starts in the file (in a collection Apple's kexts come first)."""
    if struct.unpack_from("<I", d, 12)[0] != 12: return 0
    off = 32
    for _ in range(struct.unpack_from("<I", d, 16)[0]):
        cmd, size = struct.unpack_from("<II", d, off)
        if cmd == 0x80000035 and b"com.apple.kernel\0" in d[off:off + size]:
            at = struct.unpack_from("<Q", d, off + 16)[0]; p = at + 32
            while d[p + 8:p + 20] != b"__TEXT_EXEC\0": p += struct.unpack_from("<I", d, p + 4)[0]
            return struct.unpack_from("<Q", d, p + 40)[0]
        off += size

def kernel(name, want, code=0, change=None):
    """The real EL2 kernel, loaded by the real loader, up to the instruction that turns the MMU on; then its entry on CPU 4 and CPU 1."""
    d = W / name.replace(" ", "-"); d.mkdir(); image = XNU.read_bytes()
    sym = {l.split()[2]: "0x" + l.split()[0] for l in sp.run(["llvm-nm", SYMBOLS], text=True, stdout=sp.PIPE, stderr=sp.DEVNULL).stdout.splitlines() if l.endswith((" _arm_init", " _reset_vector"))}
    if change: at = image.find(change, kernel_code(image)); assert at > 0; image = image[:at] + struct.pack("<I", 0xD503201F) + image[at + 4:]
    (d / "xnu.macho").write_bytes(image)
    if KC: shutil.copyfile(STAGE / "ramdisk.img", d / "ramdisk.img"); shutil.copyfile(f"{XNU}.adt", d / "xnu.macho.adt"); shutil.copyfile(f"{XNU}.trustcache", d / "xnu.macho.trustcache")
    else: sp.run([sys.executable, ROOT / "tools/stage1-kernel/build_x1e_adt.py", "--el2", "--output", d / "xnu.macho.adt"], check=True, stdout=sp.DEVNULL)
    r = sp.run([W / "harness", ROOT / "build/el2-efi/darwinboot-el2.efi", d, XARGS.replace(" - ", r" \ramdisk.img ") if KC else XARGS, "2", W / (d.name + ".ppm")], text=True, errors="replace", stdout=sp.PIPE, stderr=sp.STDOUT,
               env=os.environ | {"KERNEL": sym["_arm_init"], "RESET": sym["_reset_vector"], "LIMIT": "40"}, timeout=60); shutil.rmtree(d); (W / (d.name + ".ppm")).unlink(missing_ok=True)
    return f"E2 kernel: {name}", r.returncode == code and all(w in r.stdout for w in want), r.stdout + f"\nexit {r.returncode}"

def handoff(name):
    """A staged XNU menu entry: does the loader find its files and hand the kernel over in the right level?"""
    lev = 2 if name == "el2" else 1
    r = sp.run([W / "harness", EFI, STAGE, menu(name), str(lev), W / f"hand-{name}.ppm"], text=True, errors="replace", stdout=sp.PIPE, stderr=sp.STDOUT, env=os.environ | {"KERNEL": "1", "DUMP": str(W / f"hand-{name}.bin"), "LIMIT": "40", "WINDOW_GIB": "9"}, timeout=60)
    return f"loader+XNU: menu {name} options", r.returncode == 0 and "HARNESS END: memory written" in r.stdout and f"level EL{lev}," in r.stdout and options(name).encode() + b"\0" in (W / f"hand-{name}.bin").read_bytes(), r.stdout   # as the kernel finds them; the loader's own line is cut off

def qemu(name):
    """The staged kernel with the menu's own boot args, to its verdict and on to its restart."""
    lev = 2 if name == "el2" else 1; args = options(name)
    smp = 6 if "x1e-smp-first=4" in args else 4 if "x1e-smp-test=1" in args else 1; verdict = f"RESULT: PASS (EL{1 if V1 else lev}" + (f", {smp} of {smp} CPUs)" if smp > 1 else ")")
    r = sp.run([sys.executable, HERE / "qemu-run.py", "--smp", str(smp), "--name", "menu-" + name, "--kernel", STAGE / f"xnu-el{lev}.macho", "--only-args=" + args, "--time", "960" if (KC and V3D4) else "840" if (KC and V3D3) else "660" if (KC and (V3B or V3C or V3D1 or V3D2)) else "600" if (KC and V3A) else "420" if KC else "170"] + (["--ramdisk", STAGE / "ramdisk.img"] if KC else []) + (["--el1"] if lev == 1 else ["--monitor"] if V1 else []) + ["--disk", "good"] * ("x1e-nlog=2" in args), text=True, errors="replace", stdout=sp.PIPE, stderr=sp.STDOUT)
    r.stdout += (ROOT / "build/xnu-el2/qemu" / f"menu-{name}/serial.log").read_text(errors="replace")
    more = ("memory shareability 3, table walks 3 and 3", "RESULT 2: PASS") if "x1e-setway=2" in args else ()
    if "x1e-smp-hold" in args: more += ("CPU 4 MMU: all six the same", "errors 0: ok", "CPU 4 step 33", "CPU 4 step 22")
    if V2 and lev == 2:
        more += (f"V2 RESULT: PASS ({smp} of {smp} CPUs",)
        if V3A or V3B or V3C or V3D1 or V3D2 or V3D3 or V3D4 or P1SOAK: assert "x1e-vm=1" in args
        elif "x1e-vm=1" in args: more += ("V2 BENCH (1-CPU uncontended, 200 ms):", f"V2 BENCH ({smp}-CPU synchronized, 200 ms):")
        else: more += (f"virtual machines ok: ",); assert "x1e-vm=2" in args
    if V3A and lev == 2: more += ("V3A GUEST: Linux is up!", "V3A GUEST RESULT: PASS", "V3-A RESULT: PASS (Linux VM from macOS user space, vCPUs 2)")
    if V3B and lev == 2: more += ("V3B: runc rc=0 out=V3B CONTAINER OK", "V3B: docker run rc=0 out=V3B CONTAINER OK", "V3B RESULT: PASS", "V3-B RESULT: PASS (Linux VM from macOS user space, vCPUs 2)")
    if V3C and lev == 2: more += ("[docker] version:", "[docker] images:", "[docker] run output: V3C CONTAINER OK", "V3-C RESULT: PASS (macOS /docker over virtio-vsock, vCPUs 2)")
    if V3D1 and lev == 2: more += ("SELFTEST RESULT: PASS", "cpus=4", "[docker] version:", "[docker] images:", "[docker] run output: V3C CONTAINER OK", "V3-D1 RESULT: PASS (selftest + 4-vCPU /docker over vsock, vCPUs 4)")
    if V3D2 and lev == 2: more += ("SELFTEST RESULT: PASS", "cpus=4", "D2 TEST RESULT: PASS", "active_leaked=0", "V3-D2 RESULT: PASS (selftest + 4-vCPU concurrent vsock/docker/portfwd, vCPUs 4)")
    if V3D3 and lev == 2: more += ("SELFTEST RESULT: PASS", "BLK PERSIST OK", "D3 TEST RESULT: PASS", "host_verify=PASS", "active_leaked=0", "V3-D3 RESULT: PASS (virtio-blk ext4 persist + virtio-fs share, vCPUs 4)")
    if V3D4 and lev == 2: more += ("SELFTEST RESULT: PASS", "BLK PERSIST OK", "D3 CORE RESULT: PASS", "D4 STRESS RESULT: PASS", "host_verify=PASS", "active_leaked=0", "V3-D4 RESULT: PASS (stress + concurrent host load + persist, vCPUs 4)")
    if V1: more += (f"monitor ok, {smp} cores came through it, mask 0x{(1 << smp) - 1:x}, {smp} active", "EL2 monitor answers, version 3, MMU and caches on") if lev == 2 else ("no EL2 monitor asked for",)
    if "x1e-nlog=2" in args:                                                  # every line of the console has to be on the disk, up to the restart
        d = ROOT / "build/xnu-el2/qemu" / f"menu-{name}"; disk, seen = ((d / f).read_bytes().replace(b"\r", b"") if (d / f).exists() else b"" for f in ("disk.log", "serial.log"))
        more += ("disk log: WRITING, log number 1", "disk: outside the log UNTOUCHED", "ended with a restart: True"); same = len(disk) > 5000 and disk == seen; r.stdout += "" if same else "\nWRONG: the log on the disk differs from the console"
    if lev == 2 and smp > 1 and not V1: more += ("pointer key (IA) on arrival: CPU 0 0x3c6ef372fe94f82a9e3779b97f4a7c15, CPU 4 0x00000000000000000: DIFFERENT, replaced",)
    if "x1e-smp-freeze" in args: more += ("CPU 0 goes on. CPU 4 alone, step at ms: 26@0 27@", " 22@", "CPU 4 online after"); r.stdout = re.sub(r"(step at ms:[^\n]*?)((?:\[x1e-el[12][^\n]*\r?\n)+)", r"\1", r.stdout)   # the 5 s report can fall into the middle of this line
    if KC:
        if "x1e-e4-seconds=0" in args:
            more += ("arm64 child: exit code 42, signal 0  ok", "arm64e child, pointer authentication: exit code 42, signal 0  ok", "key: exit code 0, signal 9  ok", "unsigned pointer in a system call: exit code 0, signal 11  ok",
                     f"E4 RESULT: PASS (user space, {smp} CPUs", "QEMU ended by itself")
        else:
            more += ("arm64 child: exit code 42, signal 0  ok", "arm64e child, pointer authentication: exit code 42, signal 0  ok", "key: exit code 0, signal 9  ok", "unsigned pointer in a system call: exit code 0, signal 11  ok", "arm64e load: exit code 42, signal 0  ok",
                     f"E4 RESULT: PASS (user space, {smp} CPUs", "QEMU ended by itself")
        return f"QEMU: menu {name}, real durations, user space", all(w in r.stdout for w in (verdict, *more)) and "panic(cpu" not in r.stdout and "WRONG" not in r.stdout, r.stdout
    held, wanted = (int(m[1]) if m else -1 for m in (re.search(r"the panic stayed on the screen for (\d+) s", r.stdout), re.search(r"x1e-panic-wait=(\d+)", args)))
    return f"QEMU: menu {name}, real durations, panic readable for {held} s", held >= wanted - 1 and all(w in r.stdout for w in (verdict, *more, "pthread kernel extension not loaded", "QEMU ended by itself")), r.stdout

def no_interrupt():
    """The EL1 control driver refuses a GICv4, so no interrupt ever arrives: the kernel has to say so and restart by itself."""
    r = sp.run([sys.executable, HERE / "qemu-run.py", "--name", "no-interrupt", "--el1", "--gic", "4", "--kernel", STAGE / "xnu-el1.macho", "--time", "70", "--args", "x1e-el2-wait=60"] + (["--ramdisk", STAGE / "ramdisk.img"] if KC else []), text=True, errors="replace", stdout=sp.PIPE, stderr=sp.STDOUT)
    return "QEMU: no timer interrupt is reported, then a restart", all(w in r.stdout for w in ("no timer interrupt in 5 s: GIC revision 4", "RESULT: FAIL (EL1)", "QEMU ended by itself")) and "PASS" not in r.stdout, r.stdout

def damaged():
    """One changed byte in launchd: the code signature check has to kill PID 1, the panic has to stay readable, then a restart."""
    d = W / "damaged.img"; image = bytearray((STAGE / "ramdisk.img").read_bytes()); at = image.index(b"user space runs"); image[at] ^= 0x20; d.write_bytes(image)
    r = sp.run([sys.executable, HERE / "qemu-run.py", "--name", "damaged", "--smp", "2", "--kernel", STAGE / "xnu-el2.macho", "--ramdisk", d, "--time", "60", *["--monitor"] * V1, f"--only-args=-v vc-text=1 cpus=2 {'x1e-monitor=1' if V1 else 'x1e-el2=1'} sheng-smp=1 rd=md0 rootauth=0 -arm64e_preview_abi x1e-reset-after=50 x1e-panic-wait=8 debug=0x14e"], text=True, errors="replace", stdout=sp.PIPE, stderr=sp.STDOUT)
    m = re.search(r"the panic stayed on the screen for (\d+) s", r.stdout)
    return f"QEMU: a changed launchd is refused, panic readable for {m[1] if m else 'no'} s", bool(m) and int(m[1]) >= 7 and all(w in r.stdout for w in ("CODE SIGNING: process 1[launchd]: rejecting invalid page", "CS_KILLED initproc failed to start", "QEMU ended by itself")), r.stdout

def injected(name, word, want, secs=30):
    """One instruction of the monitor is missing: the run must not pass, and must say what a person at the machine needs to know."""
    r = sp.run([sys.executable, HERE / "qemu-run.py", "--monitor", "--name", "i-" + (word or "nothing"), "--smp", "2", "--kernel", ROOT / "build/el2-e4/kc-el1m.macho", "--ramdisk", ROOT / "build/el2-e4/ramdisk.img", "--time", str(secs), "--break", word,
                "--only-args=-v vc-text=1 cpus=2 sheng-smp=1 x1e-smp-test=1 x1e-monitor=1 x1e-el2-wait=15 x1e-reset-after=25 x1e-panic-wait=5 rd=md0 rootauth=0 -arm64e_preview_abi droidvm-timebase-hz=24000000 debug=0x14e x1e-e4-seconds=5 x1e-e4-hold=2"], text=True, errors="replace", stdout=sp.PIPE, stderr=sp.STDOUT)
    if not word: return "QEMU monitor unchanged: the same short run passes", all(w in r.stdout + (ROOT / "build/xnu-el2/qemu/i-nothing/serial.log").read_text(errors="replace") for w in want), r.stdout
    return f"QEMU monitor without {name}: noticed", bool(re.search(r"^[1-9] instruction\(s\) of the monitor removed", r.stdout, re.M)) and not re.search(r"^0 s,|qemu-system-aarch64:", r.stdout, re.M) and all(w in r.stdout for w in want) and "E4 RESULT: PASS" not in r.stdout, r.stdout

def word(text, after=""):
    """The code of one instruction of the monitor, for injected(): given as text, or as the one that follows another."""
    if not after:
        out = sp.run(["llvm-mc", "-triple=aarch64", "-mattr=+all", "-show-encoding"], input=text, text=True, stdout=sp.PIPE, stderr=sp.PIPE).stdout
        return bytes(int(x, 16) for x in re.search(r"encoding: \[([^]]*)\]", out)[1].split(",")[::-1]).hex()
    o = next((ROOT / "build/el2-efi/work").rglob("DarwinBootEl2/**/Monitor.obj")); lines = [l.split("\t") for l in sp.run(["llvm-objdump", "-d", "--mattr=+all", o], text=True, stdout=sp.PIPE).stdout.splitlines() if "\t" in l]
    at = [i for i, l in enumerate(lines) if " ".join(l[1:]).split("//")[0].strip().lower() == after]; assert at, after
    hit = [lines[i + 1] for i in at if lines[i + 1][1] == text]; assert len(hit) == 1, (after, text, hit)
    return hit[0][0].split(":")[1].strip()

def vm(name, code, want=(), smp=2):
    """V2's test with one instruction of the monitor missing. It ends at the verdict; a machine that hangs or panics before it is noticed as well."""
    n = "vm-" + (code.replace(",", "-") or f"unchanged{smp}")
    r = sp.run([sys.executable, HERE / "qemu-run.py", "--monitor", "--name", n, "--smp", str(smp), "--kernel", ROOT / "build/el2-e4/kc-el1m.macho", "--ramdisk", ROOT / "build/el2-e4/ramdisk.img", "--time", "30", "--break", code, "--expect", "V2 RESULT",
                f"--only-args=-v vc-text=1 cpus={smp} sheng-smp=1 x1e-smp-test=1 x1e-monitor=1 x1e-vm=1 x1e-el2-wait=5 x1e-reset-after=25 x1e-panic-wait=2 rd=md0 rootauth=0 -arm64e_preview_abi droidvm-timebase-hz=24000000 debug=0x14e"], text=True, errors="replace", stdout=sp.PIPE, stderr=sp.STDOUT)
    r.stdout += (ROOT / "build/xnu-el2/qemu" / n / "serial.log").read_text(errors="replace"); up = "EL2 monitor answers" in r.stdout
    if not code: return f"QEMU virtual machines, monitor unchanged, {smp} cores", f"V2 RESULT: PASS ({smp} of {smp} CPUs" in r.stdout, r.stdout
    return f"QEMU virtual machines without {name}: noticed", up and bool(re.search(r"^[1-9] instruction\(s\) of the monitor removed", r.stdout, re.M)) and "V2 RESULT: PASS" not in r.stdout and all(w in r.stdout for w in want), r.stdout

VM = [lambda: vm("", ""), lambda: vm("", "", smp=4),
      # XNU's own state: what the guest left would stay
      lambda: vm("loading FAR_EL1", word("msr far_el1, x10"), ["FAR_EL1 is 0x"]), lambda: vm("loading TPIDR_EL0", word("msr tpidr_el0, x9"), ["TPIDR_EL0 is 0x"]), lambda: vm("loading the other stack pointer", word("msr sp_el1, x10"), []),
      lambda: vm("loading one half of a key", word("msr apgakeyhi_el1, x10"), ["S3_0_C2_C3_1 is 0x"]), lambda: vm("loading q8 and q9", word("ldp q8, q9, [x11, #0x80]"), ["XNU's changed registers"]), lambda: vm("loading FPCR", word("msr fpcr, x9"), ["XNU's changed registers"]),
      lambda: vm("loading x20 and x21", word("ldp x20, x21, [x30, #0xa0]"), []), lambda: vm("saving x20 and x21", word("stp x20, x21, [x30, #0xa0]"), []), lambda: vm("XNU's timer", word("msr cntv_cval_el0, x10"), ["CNTV_CVAL_EL0 is 0x"]),
      # what the guest may reach
      lambda: vm("the read-only check", word("tbz", "ldr x12, [x17, #0xc10]"), ["write to a read-only page is 0x"]), lambda: vm("the not-executable bit", word("orr x12, x12, #0x40000000000000"), ["jump into data is 0x"]),
      lambda: vm("closing the GIC", word("msr S3_4_C12_C11_0, x9"), ["closed instruction"]), lambda: vm("closing the counters and debug", word("msr mdcr_el2, x9"), ["closed instruction"]),
      lambda: vm("dropping translations", word("tlbi vmalls12e1is"), ["the guest never saw what came after is 0xbad"]), lambda: vm("the check of the guest's level", word("b.ne", "cmp x10, #0x10"), ["monitor: FAULT vector 4"]),
      lambda: vm("the end of XNU's memory", word("b.hs", "cmp x3, x11"), ["x1e_vm_map(vm, G_LATE"]), lambda: vm("the guest address of a refused access", word("at s1e1r, x27"), []),
      lambda: vm("marking a machine as running", "b50000e9", ["a machine that runs"]), lambda: vm("the machine's tables", word("msr vttbr_el2, x9"), []),
      lambda: vm("the guest's traps", word("ldr", "msr vtcr_el2, x9"), []), lambda: vm("the reason", word("stp x26, x28, [x19, #0x10]"), ["answer x2, ESR"]),
      # V3: CNTHP proxy timer, vGIC list registers, guest virtual timer
      lambda: vm("arming CNTHP proxy timer", word("msr cnthp_ctl_el2, x13"), []),
      lambda: vm("loading ICH_LR0_EL2", word("msr S3_4_C12_C12_0, x9"), ["guest ACKed expected vINTID"]),
      lambda: vm("loading guest CNTV_CTL_EL0", word("msr cntv_ctl_el0, x9"), ["CNTV_CTL_EL0 is 0x0"]),
      lambda: vm("counting active vCPUs", "540001e1", ["destroy while mvCPU 0 active returns -3", "a machine that runs is not destroyed"]),
      # D1 / P1-b: security hardening & 4 invariants
      lambda: vm("CheckSafeRange pool/vcpu check in VmMap", "b5ffe260", ["x1e_vm_map(vm, G_LATE, x1e_vm_pa(c, P_"]),
      lambda: vm("CheckMemAndPools in VcpuRun", "b5000220", ["x1e_vm_once(c, vm, x1e_vm_pa(c, P_POOL))"]),
      lambda: vm("inv3 refuse explicit vCPU owned by another VM", "374002e8", ["x1e_vm_once(c, c->vm[1], x1e_vm_pa(c, P_VCPU))"]),
      lambda: vm("inv4 clear VM_VCPUS on VmDestroy", "a9007dbf,a9017dbf", ["inv4 tmp_vm2 cannot use stale P_LATE"])]

def forbidden():
    """The loader's monitor must not touch CNTPOFF_EL2 (resets this chip) and must stay below its own data."""
    o = next((ROOT / "build/el2-efi/work").rglob("DarwinBootEl2/**/Monitor.obj")); d = sp.run(["llvm-objdump", "-d", "--mattr=+all", o], text=True, stdout=sp.PIPE).stdout
    end = [int(l.split()[0], 16) for l in sp.run(["llvm-nm", o], text=True, stdout=sp.PIPE).stdout.splitlines() if l.endswith("DarwinMonitorEnd")]
    return "monitor: code size and registers", len(end) == 1 and end[0] <= 0x4000 and "CNTPOFF" not in d.upper() and "S3_4_C14_C0_6" not in d.upper() and bool(re.search(r"^ +800: \S+ +\tmsr\tDAIFSet, #0xf", d, re.M)) and bool(re.search(r"cmp\tw29, #0x8\b.*mov\tw0, #0x9", d, re.S)), d[:3000] + str(end)

def nlog(kind, want, args="x1e-nlog=2", extra=(), writes=False):
    """x1e-nlog on a disk that differs from the target's in one thing: it must not write a single byte."""
    n = "n-" + (kind + "-smmu" if extra else kind + args[-1])
    r = sp.run([sys.executable, HERE / "qemu-run.py", "--monitor", "--name", n, "--time", "30", "--disk", kind, *extra, "--args", args], text=True, errors="replace", stdout=sp.PIPE, stderr=sp.STDOUT)
    r.stdout += (ROOT / "build/xnu-el2/qemu" / n / "serial.log").read_text(errors="replace")
    return f"QEMU disk log: {' '.join((kind, args, *extra))}: {want}", want in r.stdout and "disk: outside the log UNTOUCHED / the log's place " + ("written" if writes else "unchanged") in r.stdout, r.stdout

NLOG = [lambda: nlog("good", "disk log: WRITING, log number 1", writes=True), lambda: nlog("old", "disk log: WRITING, log number 8", writes=True), lambda: nlog("good", "WRITING, log number 1", extra=["--smmu"], writes=True),
        lambda: nlog("good", "writing not asked for", "x1e-nlog=1"), lambda: nlog("moved", "partitions differ"), lambda: nlog("nodaily", "the everyday log is not in front"), lambda: nlog("dirty", "our place is not empty"), lambda: nlog("size", "another disk")]
def poweroff_to_reset(code=""):
    """SYSTEM_OFF from XNU must be turned into SYSTEM_RESET by the monitor: without -no-reboot, QEMU resets (stays alive) instead of shutting down (exits)."""
    n = "po-" + (code or "unchanged")
    r = sp.run([sys.executable, HERE / "qemu-run.py", "--monitor", "--allow-reboot", "--name", n, "--smp", "1", "--kernel", ROOT / "build/el2-e4/kc-el1m.macho", "--ramdisk", ROOT / "build/el2-e4/ramdisk.img", "--time", "12", "--break", code,
                "--only-args=-v vc-text=1 cpus=1 x1e-monitor=1 x1e-test-poweroff=1 rd=md0 rootauth=0 -arm64e_preview_abi droidvm-timebase-hz=24000000 debug=0x14e"], text=True, errors="replace", stdout=sp.PIPE, stderr=sp.STDOUT)
    text = r.stdout + (ROOT / "build/xnu-el2/qemu" / n / "serial.log").read_text(errors="replace")
    saw = "testing PSCI SYSTEM_OFF" in text
    ended = "QEMU ended by itself" in text
    if not code:
        return "QEMU monitor turns SYSTEM_OFF into SYSTEM_RESET", saw and not ended, text
    return "QEMU monitor without SYSTEM_OFF->RESET: shuts down", saw and ended and bool(re.search(r"^[1-9] instruction\(s\) of the monitor removed", r.stdout, re.M)), text

INJECTED = [lambda: injected("nothing", "", ["RESULT: PASS (EL1, 2 of 2 CPUs)", "E4 RESULT: PASS (user space, 2 CPUs", "QEMU ended by itself"], 40),
            lambda: injected("the GIC reset", "d51ccb1f", ["monitor: FAULT vector 8, MPIDR 0x80000000", "monitor: the screen shows the same"], 20),
            lambda: injected("the debug reset", "d51c112a", ["monitor: FAULT vector 8", "monitor: the screen shows the same"], 20),
            lambda: injected("one pointer key", "d5182109", ["panic(cpu"], 40), lambda: injected("its answer", "528f063e", ["x1e-monitor=1, but no monitor answers in EL2"]),
            lambda: injected("the CPU_ON redirection", word("b.eq", "cmp w29, #0x3"), []), lambda: injected("the CPU number", "d51c00a9", []),
            lambda: poweroff_to_reset(""), lambda: poweroff_to_reset("52800120")]

def scan():
    r = sp.run([sys.executable, HERE / "scan-kernel.py", XNU], text=True, stdout=sp.PIPE, stderr=sp.STDOUT); return "E2 kernel: no instruction that is wrong in EL2", r.returncode == 0, r.stdout

def semicolons():
    """For Apple targets the assembler takes ';' as the start of a comment: in asm("isb; mrs ...") only the isb is built. That made every panic restart at once."""
    bad = []
    for t in ("el2", "el1c"):
        X = ROOT / f"build/xnu-{t}/build/xnu-x1e"
        for f in [f for d in ("xnu/osfmk/arm", "xnu/osfmk/arm64", "xnu/pexpert/arm", "platform/ArmCpu") for f in (X / d).rglob("*") if f.suffix in (".c", ".cpp", ".h")]:
            bad += [f"{f}:{n}: {l.strip()}" for n, l in enumerate(f.read_text(errors="replace").splitlines(), 1) if re.search(r'asm(__)?\b[^"]*"[^"]*;\s*[A-Za-z]', l)]
    return "kernel sources: no ';' between instructions in asm()", not bad, "\n".join(bad)

def menu(name):
    """What the staged menu entry hands to the loader."""
    a = (OUT / f"args-{name}.txt").read_text()
    return a.split(" ", 3)[3] if name == "el2" else a

def options(name):
    """The boot args: what follows the kernel and the RAM disk."""
    return menu(name).split(" ", 2)[2]

def v3a_test(name, vcpus=2, corrupt_initrd=False):
    """A-level Linux VM test in QEMU, and fault injection when guest-initrd.gz is corrupted."""
    rd = ROOT / "build/el2-e4/ramdisk-v3a.img"
    if corrupt_initrd:
        rd_copy = W / "ramdisk-v3a-bad-initrd.img"
        img = bytearray(rd.read_bytes())
        # Parse N4KROOT v2 header to locate guest-initrd.gz
        _, ver, nent = struct.unpack_from("<8sII", img, 0)
        assert ver == 2
        off = 0
        for i in range(nent):
            nm, foff, fsz = struct.unpack_from("<32sQQ", img, 16 + i * 48)
            if nm.rstrip(b"\0") == b"guest-initrd.gz":
                off = foff; break
        assert off > 0
        img[off] ^= 0xFF; img[off + 1] ^= 0xFF
        rd_copy.write_bytes(img)
        rd = rd_copy
    n = f"v3a-{name}"
    smp = 4 if vcpus > 1 else 2
    r = sp.run([sys.executable, HERE / "qemu-run.py", "--monitor", "--name", n, "--smp", str(smp), "--kernel", ROOT / "build/el2-v3-work/kc-v3a.macho", "--ramdisk", rd, "--time", "180", "--expect", "V3-A RESULT",
                f"--only-args=-v vc-text=1 cpus={smp} sheng-smp=1 x1e-smp-test=1 x1e-monitor=1 x1e-vm=0 x1e-vmm=1 x1e-vmm-cpus={vcpus} x1e-e4-seconds=0 x1e-e4-hold=2 x1e-el2-wait=10 x1e-reset-after=160 x1e-panic-wait=5 rd=md0 rootauth=0 -arm64e_preview_abi droidvm-timebase-hz=24000000 debug=0x14e"], text=True, errors="replace", stdout=sp.PIPE, stderr=sp.STDOUT)
    text = r.stdout + (ROOT / "build/xnu-el2/qemu" / n / "serial.log").read_text(errors="replace")
    if corrupt_initrd:
        ok = "V3-A RESULT: FAIL" in text and "V3-A RESULT: PASS" not in text and "V3A GUEST RESULT: PASS" not in text
        return f"QEMU V3-A fault ({name}): noticed", ok, text
    ok = f"V3-A RESULT: PASS (Linux VM from macOS user space, vCPUs {vcpus})" in text and "V3A GUEST RESULT: PASS" in text
    return f"QEMU V3-A ({name}): Linux guest PASS", ok, text

V3A_TESTS = [lambda: v3a_test("1cpu", 1), lambda: v3a_test("2cpu", 2), lambda: v3a_test("bad-initrd", 1, True)]

def v3b_test(name, fault=""):
    """B-level offline container test (runc + containerd + dockerd) in QEMU, plus fault injection."""
    import gzip
    rd = ROOT / "build/el2-e4/ramdisk-v3b.img"
    if fault:
        rd_copy = W / f"ramdisk-v3b-{fault}.img"
        img = bytearray(rd.read_bytes())
        _, ver, nent = struct.unpack_from("<8sII", img, 0)
        assert ver == 2
        off = sz = 0
        for i in range(nent):
            nm, foff, fsz = struct.unpack_from("<32sQQ", img, 16 + i * 48)
            if nm.rstrip(b"\0") == b"guest-initrd.gz":
                off, sz = foff, fsz; break
        assert off > 0 and sz > 0
        raw = bytearray(gzip.decompress(bytes(img[off:off + sz])))
        if fault == "no-overlay":
            assert b"lib/modules/overlay.ko" in raw
            raw = raw.replace(b"lib/modules/overlay.ko", b"lib/modules/overlaX.ko", 1)
        elif fault == "bad-image":
            at = raw.find(b"manifest.json\x00")
            assert at > 0
            raw[at] = ord("X")
        gz = gzip.compress(bytes(raw), compresslevel=6)
        slot_end = off + ((sz + 4095) & ~4095)
        if off + len(gz) > slot_end:
            gz = gzip.compress(bytes(raw), compresslevel=9)
        assert off + len(gz) <= slot_end, f"repacked initrd grew too large: {len(gz)} > {slot_end - off}"
        img[off:off + len(gz)] = gz
        struct.pack_into("<32sQQ", img, 16 + i * 48, b"guest-initrd.gz".ljust(32, b"\0"), off, len(gz))
        img[off + len(gz):slot_end] = b"\0" * (slot_end - (off + len(gz)))
        rd_copy.write_bytes(img)
        rd = rd_copy
    n = f"v3b-{name}"
    r = sp.run([sys.executable, HERE / "qemu-run.py", "--monitor", "--name", n, "--smp", "4", "--kernel", ROOT / "build/el2-v3-work/kc-v3b.macho", "--ramdisk", rd, "--time", "300", "--expect", "V3-B RESULT",
                "--only-args=-v vc-text=1 cpus=4 sheng-smp=1 x1e-smp-test=1 x1e-monitor=1 x1e-vm=0 x1e-vmm=2 x1e-vmm-cpus=2 x1e-e4-seconds=0 x1e-e4-hold=2 x1e-el2-wait=10 x1e-reset-after=280 x1e-panic-wait=5 rd=md0 rootauth=0 -arm64e_preview_abi droidvm-timebase-hz=24000000 debug=0x14e"], text=True, errors="replace", stdout=sp.PIPE, stderr=sp.STDOUT)
    text = r.stdout + (ROOT / "build/xnu-el2/qemu" / n / "serial.log").read_text(errors="replace")
    if fault:
        ok = "V3-B RESULT: FAIL" in text and "V3-B RESULT: PASS" not in text and "V3B RESULT: PASS" not in text
        return f"QEMU V3-B fault ({name}): noticed", ok, text
    ok = ("V3-B RESULT: PASS (Linux VM from macOS user space, vCPUs 2)" in text and
          "V3B: runc rc=0 out=V3B CONTAINER OK" in text and
          "V3B: docker run rc=0 out=V3B CONTAINER OK" in text and
          "V3B RESULT: PASS" in text)
    return f"QEMU V3-B ({name}): offline containers PASS", ok, text

V3B_TESTS = [lambda: v3b_test("2cpu"), lambda: v3b_test("no-overlay", "no-overlay"), lambda: v3b_test("bad-image", "bad-image")]

def v3c_test(name, fault=""):
    """C-level macOS /docker -> virtio-vsock -> Linux dockerd test in QEMU, plus fault injection."""
    import gzip
    rd = ROOT / "build/el2-e4/ramdisk-v3c.img"
    if fault:
        rd_copy = W / f"ramdisk-v3c-{fault}.img"
        img = bytearray(rd.read_bytes())
        _, ver, nent = struct.unpack_from("<8sII", img, 0)
        assert ver == 2
        off = sz = 0
        for i in range(nent):
            nm, foff, fsz = struct.unpack_from("<32sQQ", img, 16 + i * 48)
            if nm.rstrip(b"\0") == b"guest-initrd.gz":
                off, sz = foff, fsz; break
        assert off > 0 and sz > 0
        raw = bytearray(gzip.decompress(bytes(img[off:off + sz])))
        if fault == "no-vsock":
            assert b"lib/modules/vsock.ko" in raw
            raw = raw.replace(b"lib/modules/vsock.ko", b"lib/modules/vsocX.ko", 1)
        elif fault == "bad-image":
            at = raw.find(b"manifest.json\x00")
            assert at > 0
            raw[at] = ord("X")
        gz = gzip.compress(bytes(raw), compresslevel=6)
        slot_end = off + ((sz + 4095) & ~4095)
        if off + len(gz) > slot_end:
            gz = gzip.compress(bytes(raw), compresslevel=9)
        assert off + len(gz) <= slot_end, f"repacked initrd grew too large: {len(gz)} > {slot_end - off}"
        img[off:off + len(gz)] = gz
        struct.pack_into("<32sQQ", img, 16 + i * 48, b"guest-initrd.gz".ljust(32, b"\0"), off, len(gz))
        img[off + len(gz):slot_end] = b"\0" * (slot_end - (off + len(gz)))
        rd_copy.write_bytes(img)
        rd = rd_copy
    n = f"v3c-{name}"
    r = sp.run([sys.executable, HERE / "qemu-run.py", "--monitor", "--name", n, "--smp", "4", "--kernel", ROOT / "build/el2-v3-work/kc-v3c.macho", "--ramdisk", rd, "--time", "300", "--expect", "V3-C RESULT",
                "--only-args=-v vc-text=1 cpus=4 sheng-smp=1 x1e-smp-test=1 x1e-monitor=1 x1e-vm=0 x1e-vmm=3 x1e-vmm-cpus=2 x1e-e4-seconds=0 x1e-e4-hold=2 x1e-el2-wait=10 x1e-reset-after=280 x1e-panic-wait=5 rd=md0 rootauth=0 -arm64e_preview_abi droidvm-timebase-hz=24000000 debug=0x14e"], text=True, errors="replace", stdout=sp.PIPE, stderr=sp.STDOUT)
    text = r.stdout + (ROOT / "build/xnu-el2/qemu" / n / "serial.log").read_text(errors="replace")
    if fault:
        ok = "V3-C RESULT: FAIL" in text and "V3-C RESULT: PASS" not in text
        return f"QEMU V3-C fault ({name}): noticed", ok, text
    ok = ("[docker] version:" in text and
          "[docker] images:" in text and
          "[docker] run output: V3C CONTAINER OK" in text and
          "V3-C RESULT: PASS (macOS /docker over virtio-vsock, vCPUs 2)" in text)
    return f"QEMU V3-C ({name}): /docker over vsock PASS", ok, text

V3C_TESTS = [lambda: v3c_test("2cpu"), lambda: v3c_test("no-vsock", "no-vsock"), lambda: v3c_test("bad-image", "bad-image")]

def v3d1_test(name, fault=""):
    """D1 hardened 4-vCPU Linux VM + /vmm --selftest + /docker over virtio-vsock, plus fault injection."""
    import gzip
    rd = ROOT / "build/el2-e4/ramdisk-v3d1.img"
    if fault:
        rd_copy = W / f"ramdisk-v3d1-{fault}.img"
        img = bytearray(rd.read_bytes())
        _, ver, nent = struct.unpack_from("<8sII", img, 0)
        assert ver == 2
        off = sz = 0
        for i in range(nent):
            nm, foff, fsz = struct.unpack_from("<32sQQ", img, 16 + i * 48)
            if nm.rstrip(b"\0") == b"guest-initrd.gz":
                off, sz = foff, fsz; break
        assert off > 0 and sz > 0
        raw = bytearray(gzip.decompress(bytes(img[off:off + sz])))
        if fault == "no-vsock":
            assert b"lib/modules/vsock.ko" in raw
            raw = raw.replace(b"lib/modules/vsock.ko", b"lib/modules/vsocX.ko", 1)
        elif fault == "bad-image":
            at = raw.find(b"manifest.json\x00")
            assert at > 0
            raw[at] = ord("X")
        gz = gzip.compress(bytes(raw), compresslevel=6)
        slot_end = off + ((sz + 4095) & ~4095)
        if off + len(gz) > slot_end:
            gz = gzip.compress(bytes(raw), compresslevel=9)
        assert off + len(gz) <= slot_end, f"repacked initrd grew too large: {len(gz)} > {slot_end - off}"
        img[off:off + len(gz)] = gz
        struct.pack_into("<32sQQ", img, 16 + i * 48, b"guest-initrd.gz".ljust(32, b"\0"), off, len(gz))
        img[off + len(gz):slot_end] = b"\0" * (slot_end - (off + len(gz)))
        rd_copy.write_bytes(img)
        rd = rd_copy
    n = f"v3d1-{name}"
    r = sp.run([sys.executable, HERE / "qemu-run.py", "--monitor", "--name", n, "--smp", "6", "--kernel", ROOT / "build/el2-v3-work/kc-v3d1.macho", "--ramdisk", rd, "--time", "360", "--expect", "V3-D1 RESULT",
                "--only-args=-v vc-text=1 cpus=6 sheng-smp=1 x1e-smp-test=1 x1e-monitor=1 x1e-vm=0 x1e-vmm=4 x1e-vmm-cpus=4 x1e-e4-seconds=0 x1e-e4-hold=2 x1e-el2-wait=10 x1e-reset-after=340 x1e-panic-wait=5 rd=md0 rootauth=0 -arm64e_preview_abi droidvm-timebase-hz=24000000 debug=0x14e"], text=True, errors="replace", stdout=sp.PIPE, stderr=sp.STDOUT)
    text = r.stdout + (ROOT / "build/xnu-el2/qemu" / n / "serial.log").read_text(errors="replace")
    if fault:
        ok = "V3-D1 RESULT: FAIL" in text and "V3-D1 RESULT: PASS" not in text
        return f"QEMU V3-D1 fault ({name}): noticed", ok, text
    ok = ("SELFTEST RESULT: PASS" in text and
          "cpus=4" in text and
          "V3C DOCKERD READY" in text and
          "[docker] run output: V3C CONTAINER OK" in text and
          "V3-D1 RESULT: PASS (selftest + 4-vCPU /docker over vsock, vCPUs 4)" in text)
    return f"QEMU V3-D1 ({name}): selftest + 4-vCPU /docker PASS", ok, text

V3D1_TESTS = [lambda: v3d1_test("4cpu"), lambda: v3d1_test("no-vsock", "no-vsock"), lambda: v3d1_test("bad-image", "bad-image")]

def v3d2_test(name, fault=""):
    """D2 concurrent virtio-vsock, HTTP/1.1 keep-alive/chunked/Upgrade, port forwarding, multi-container."""
    import gzip
    rd = ROOT / "build/el2-e4/ramdisk-v3d2.img"
    if fault:
        rd_copy = W / f"ramdisk-v3d2-{fault}.img"
        img = bytearray(rd.read_bytes())
        _, ver, nent = struct.unpack_from("<8sII", img, 0)
        assert ver == 2
        off = sz = 0
        for i in range(nent):
            nm, foff, fsz = struct.unpack_from("<32sQQ", img, 16 + i * 48)
            if nm.rstrip(b"\0") == b"guest-initrd.gz":
                off, sz = foff, fsz; break
        assert off > 0 and sz > 0
        raw = bytearray(gzip.decompress(bytes(img[off:off + sz])))
        if fault == "no-proxy":
            assert b"usr/bin/docker-proxy" in raw
            raw = raw.replace(b"usr/bin/docker-proxy", b"usr/bin/docker-proxX", 1)
        elif fault == "no-vsock":
            assert b"lib/modules/vsock.ko" in raw
            raw = raw.replace(b"lib/modules/vsock.ko", b"lib/modules/vsocX.ko", 1)
        gz = gzip.compress(bytes(raw), compresslevel=6)
        slot_end = off + ((sz + 4095) & ~4095)
        if off + len(gz) > slot_end:
            gz = gzip.compress(bytes(raw), compresslevel=9)
        assert off + len(gz) <= slot_end, f"repacked initrd grew too large: {len(gz)} > {slot_end - off}"
        img[off:off + len(gz)] = gz
        struct.pack_into("<32sQQ", img, 16 + i * 48, b"guest-initrd.gz".ljust(32, b"\0"), off, len(gz))
        img[off + len(gz):slot_end] = b"\0" * (slot_end - (off + len(gz)))
        rd_copy.write_bytes(img)
        rd = rd_copy
    n = f"v3d2-{name}"
    r = sp.run([sys.executable, HERE / "qemu-run.py", "--monitor", "--name", n, "--smp", "6", "--kernel", ROOT / "build/el2-v3-work/kc-v3d2.macho", "--ramdisk", rd, "--time", "420", "--expect", "V3-D2 RESULT",
                "--only-args=-v vc-text=1 cpus=6 sheng-smp=1 x1e-smp-test=1 x1e-monitor=1 x1e-vm=0 x1e-vmm=5 x1e-vmm-cpus=4 x1e-e4-seconds=0 x1e-e4-hold=2 x1e-el2-wait=10 x1e-reset-after=400 x1e-panic-wait=5 rd=md0 rootauth=0 -arm64e_preview_abi droidvm-timebase-hz=24000000 debug=0x14e"], text=True, errors="replace", stdout=sp.PIPE, stderr=sp.STDOUT)
    text = r.stdout + (ROOT / "build/xnu-el2/qemu" / n / "serial.log").read_text(errors="replace")
    if fault:
        ok = "V3-D2 RESULT: FAIL" in text and "V3-D2 RESULT: PASS" not in text
        return f"QEMU V3-D2 fault ({name}): noticed", ok, text
    ok = ("SELFTEST RESULT: PASS" in text and
          "cpus=4" in text and
          "V3D2 DOCKERD READY" in text and
          "D2 TEST RESULT: PASS" in text and
          "active_leaked=0" in text and
          "V3-D2 RESULT: PASS (selftest + 4-vCPU concurrent vsock/docker/portfwd, vCPUs 4)" in text)
    return f"QEMU V3-D2 ({name}): concurrent vsock/docker/portfwd PASS", ok, text

V3D2_TESTS = [lambda: v3d2_test("4cpu"), lambda: v3d2_test("no-proxy", "no-proxy"), lambda: v3d2_test("no-vsock", "no-vsock")]

def v3d3_test(name, fault=None):
    import gzip
    rd = ROOT / "build/el2-e4/ramdisk-v3d3.img"
    if fault:
        rd_copy = W / f"ramdisk-v3d3-{name}.img"
        img = bytearray(rd.read_bytes())
        cnt = struct.unpack_from("<I", img, 12)[0]
        idx = next(i for i in range(cnt) if img[16 + i * 48:16 + i * 48 + 15] == b"guest-initrd.gz")
        off, sz = struct.unpack_from("<QQ", img, 16 + idx * 48 + 32)
        raw = bytearray(gzip.decompress(bytes(img[off:off + sz])))
        if fault == "no-virtiofs":
            assert b"lib/modules/virtiofs.ko" in raw
            raw = raw.replace(b"lib/modules/virtiofs.ko", b"lib/modules/virtiofX.ko", 1)
        elif fault == "no-mke2fs":
            assert b"usr/bin/mke2fs" in raw
            raw = raw.replace(b"usr/bin/mke2fs", b"usr/bin/mke2fX", 1)
        gz = gzip.compress(bytes(raw), compresslevel=6)
        slot_end = off + ((sz + 4095) & ~4095)
        if off + len(gz) > slot_end:
            gz = gzip.compress(bytes(raw), compresslevel=9)
        assert off + len(gz) <= slot_end, f"repacked initrd grew too large: {len(gz)} > {slot_end - off}"
        img[off:off + len(gz)] = gz
        struct.pack_into("<32sQQ", img, 16 + idx * 48, b"guest-initrd.gz".ljust(32, b"\0"), off, len(gz))
        img[off + len(gz):slot_end] = b"\0" * (slot_end - (off + len(gz)))
        rd_copy.write_bytes(img)
        rd = rd_copy
    n = f"v3d3-{name}"
    r = sp.run([sys.executable, HERE / "qemu-run.py", "--monitor", "--name", n, "--smp", "6", "--kernel", ROOT / "build/el2-v3-work/kc-v3d3.macho", "--ramdisk", rd, "--time", "480", "--expect", "V3-D3 RESULT",
                "--only-args=-v vc-text=1 cpus=6 sheng-smp=1 x1e-smp-test=1 x1e-monitor=1 x1e-vm=0 x1e-vmm=6 x1e-vmm-cpus=4 x1e-e4-seconds=0 x1e-e4-hold=2 x1e-el2-wait=10 x1e-reset-after=460 x1e-panic-wait=5 rd=md0 rootauth=0 -arm64e_preview_abi droidvm-timebase-hz=24000000 debug=0x14e"], text=True, errors="replace", stdout=sp.PIPE, stderr=sp.STDOUT)
    text = r.stdout + (ROOT / "build/xnu-el2/qemu" / n / "serial.log").read_text(errors="replace")
    if fault:
        ok = "V3-D3 RESULT: FAIL" in text and "V3-D3 RESULT: PASS" not in text
        return f"QEMU V3-D3 fault ({name}): noticed", ok, text
    ok = ("SELFTEST RESULT: PASS" in text and
          "BLK PERSIST OK" in text and
          "V3D3 DOCKERD READY" in text and
          "D3 TEST RESULT: PASS" in text and
          "host_verify=PASS" in text and
          "active_leaked=0" in text and
          "V3-D3 RESULT: PASS (virtio-blk ext4 persist + virtio-fs share, vCPUs 4)" in text)
    return f"QEMU V3-D3 ({name}): virtio-blk ext4 persist + virtio-fs PASS", ok, text

V3D3_TESTS = [lambda: v3d3_test("4cpu"), lambda: v3d3_test("no-virtiofs", "no-virtiofs"), lambda: v3d3_test("no-mke2fs", "no-mke2fs")]

def v3d4_test(name, fault=None):
    import gzip
    rd = ROOT / "build/el2-e4/ramdisk-v3d4.img"
    if fault:
        rd_copy = W / f"ramdisk-v3d4-{name}.img"
        img = bytearray(rd.read_bytes())
        cnt = struct.unpack_from("<I", img, 12)[0]
        idx = next(i for i in range(cnt) if img[16 + i * 48:16 + i * 48 + 15] == b"guest-initrd.gz")
        off, sz = struct.unpack_from("<QQ", img, 16 + idx * 48 + 32)
        raw = bytearray(gzip.decompress(bytes(img[off:off + sz])))
        if fault == "no-virtiofs":
            assert b"lib/modules/virtiofs.ko" in raw
            raw = raw.replace(b"lib/modules/virtiofs.ko", b"lib/modules/virtiofX.ko", 1)
        elif fault == "bad-image":
            assert b"manifest.json\x00\x00\x00\x00" in raw
            raw = raw.replace(b"manifest.json\x00\x00\x00\x00", b"manifest.jsoX\x00\x00\x00\x00", 1)
        gz = gzip.compress(bytes(raw), compresslevel=6)
        slot_end = off + ((sz + 4095) & ~4095)
        if off + len(gz) > slot_end:
            gz = gzip.compress(bytes(raw), compresslevel=9)
        assert off + len(gz) <= slot_end, f"repacked initrd grew too large: {len(gz)} > {slot_end - off}"
        img[off:off + len(gz)] = gz
        struct.pack_into("<32sQQ", img, 16 + idx * 48, b"guest-initrd.gz".ljust(32, b"\0"), off, len(gz))
        img[off + len(gz):slot_end] = b"\0" * (slot_end - (off + len(gz)))
        rd_copy.write_bytes(img)
        rd = rd_copy
    n = f"v3d4-{name}"
    r = sp.run([sys.executable, HERE / "qemu-run.py", "--monitor", "--name", n, "--smp", "6", "--kernel", ROOT / "build/el2-v3-work/kc-v3d4.macho", "--ramdisk", rd, "--time", "600", "--expect", "V3-D4 RESULT",
                "--only-args=-v vc-text=1 cpus=6 sheng-smp=1 x1e-smp-test=1 x1e-monitor=1 x1e-vm=0 x1e-vmm=7 x1e-vmm-cpus=4 x1e-e4-seconds=0 x1e-e4-hold=2 x1e-el2-wait=10 x1e-reset-after=560 x1e-panic-wait=5 rd=md0 rootauth=0 -arm64e_preview_abi droidvm-timebase-hz=24000000 debug=0x14e"], text=True, errors="replace", stdout=sp.PIPE, stderr=sp.STDOUT)
    text = r.stdout + (ROOT / "build/xnu-el2/qemu" / n / "serial.log").read_text(errors="replace")
    if fault:
        ok = "V3-D4 RESULT: FAIL" in text and "V3-D4 RESULT: PASS" not in text
        return f"QEMU V3-D4 fault ({name}): noticed", ok, text
    ok = ("SELFTEST RESULT: PASS" in text and
          "BLK PERSIST OK" in text and
          "D3 CORE RESULT: PASS" in text and
          "D4 STRESS RESULT: PASS" in text and
          "concurrent host load: ok" in text and
          "host_verify=PASS" in text and
          "active_leaked=0" in text and
          "V3-D4 RESULT: PASS (stress + concurrent host load + persist, vCPUs 4)" in text)
    return f"QEMU V3-D4 ({name}): stress + concurrent host load PASS", ok, text

V3D4_TESTS = [lambda: v3d4_test("4cpu"), lambda: v3d4_test("no-virtiofs", "no-virtiofs"), lambda: v3d4_test("bad-image", "bad-image")]

def p1soak_test():
    n = "p1soak-short"
    r = sp.run([sys.executable, HERE / "qemu-run.py", "--monitor", "--name", n, "--smp", "6", "--kernel", ROOT / "build/el2-e4/kc-el1m.macho", "--ramdisk", ROOT / "build/el2-e4/ramdisk-p1soak.img", "--disk", "good", "--time", "540",
                "--only-args=-v vc-text=1 cpus=6 sheng-smp=1 x1e-smp-test=1 x1e-monitor=1 x1e-vm=1 x1e-vmm=8 x1e-vmm-cpus=4 x1e-soak-seconds=25 x1e-report-secs=10 x1e-smmu-dump=2 x1e-nlog=2 x1e-e4-seconds=0 x1e-e4-hold=2 x1e-el2-wait=10 x1e-panic-wait=5 rd=md0 rootauth=0 -arm64e_preview_abi droidvm-timebase-hz=24000000 debug=0x14e"], text=True, errors="replace", stdout=sp.PIPE, stderr=sp.STDOUT)
    d = ROOT / "build/xnu-el2/qemu" / n
    text = r.stdout + (d / "serial.log").read_text(errors="replace")
    disk = (d / "disk.log").read_bytes().replace(b"\r", b"") if (d / "disk.log").exists() else b""
    seen = (d / "serial.log").read_bytes().replace(b"\r", b"") if (d / "serial.log").exists() else b""
    disk_eq = len(disk) > 5000 and disk == seen
    if not disk_eq:
        text += "\nWRONG: disk.log differs from serial.log"
    want = ("V2 BENCH (1-CPU uncontended, 200 ms):", "V2 BENCH (6-CPU synchronized, 200 ms):",
            "SELFTEST RESULT: PASS", "BLK PERSIST OK", "D3 CORE RESULT: PASS",
            "P1 SOAK RESULT: PASS", "P1-SOAK RESULT: PASS",
            "active_leaked=0", "errs=0", "host_verify=PASS",
            "[x1e-smmu] GROUP SMMU_APPS_CBAR", "disk: outside the log UNTOUCHED",
            "QEMU ended by itself")
    ok = disk_eq and all(w in text for w in want) and "panic(cpu" not in text
    return "QEMU P1-b soak (short 25 s + SMMU dry-run + disk log)", ok, text

P1SOAK_TESTS = [p1soak_test]

def p2_test():
    n = "p2-ro"
    r = sp.run([sys.executable, HERE / "qemu-run.py", "--monitor", "--window-gib", "8", "--keep-disk", "--name", n, "--smp", "6", "--kernel", ROOT / "build/el2-p2/kc-p2.macho", "--ramdisk", ROOT / "build/el2-e4/ramdisk-p2.img", "--disk", "p2", "--time", "600",
                "--only-args=-v vc-text=1 cpus=6 sheng-smp=1 x1e-smp-test=1 x1e-monitor=1 x1e-vm=1 x1e-p2=1 x1e-p2-read-mib=64 x1e-vmm=7 x1e-vmm-cpus=4 x1e-report-secs=10 x1e-nlog=2 x1e-e4-seconds=0 x1e-e4-hold=2 x1e-el2-wait=10 x1e-panic-wait=5 rd=md0 rootauth=0 -arm64e_preview_abi droidvm-timebase-hz=24000000 debug=0x14e"], text=True, errors="replace", stdout=sp.PIPE, stderr=sp.STDOUT)
    d = ROOT / "build/xnu-el2/qemu" / n
    seen = (d / "serial.log").read_text(errors="replace") if (d / "serial.log").exists() else ""
    disk_raw = (d / "disk.log").read_bytes().replace(b"\r", b"").decode("utf-8", "replace") if (d / "disk.log").exists() else ""
    text = r.stdout + seen
    errs = []
    # 1. Verify handoff message and zero runtime nlog writes afterwards
    m_ho = re.search(r"disk log: handed off after (\d+) writes \(state=10\)", seen)
    if not m_ho:
        errs.append("missing handoff log (state=10)")
    else:
        ho_writes = int(m_ho.group(1))
        st10 = [int(w) for w in re.findall(r"nlog_state 10, nlog_writes (\d+)", seen)]
        if len(st10) < 2:
            errs.append(f"expected >=2 runtime reports with nlog_state=10, got {len(st10)}")
        elif any(w != ho_writes for w in st10):
            errs.append(f"nlog_writes changed after handoff! handoff={ho_writes} seen={st10}")
        else:
            text += f"\nOK: handoff writes={ho_writes}, post-handoff reports={st10}"
    # 2. Cross-check SHA-256 hashes against host direct reads of disk.img
    sys.path.insert(0, str(HERE)); import disk_image
    img_path = d / "disk.img"
    if img_path.exists():
        import os
        fd = os.open(img_path, os.O_RDONLY)
        try:
            expect = {"gpt_0_33": hashlib.sha256(os.pread(fd, 34 * 512, 0)).hexdigest()}
            p5_base = disk_image.PARTS[4][0] * 512
            for mib in (0, 16, 64, 256):
                expect[f"p5_{mib}m"] = hashlib.sha256(os.pread(fd, 1024 * 1024, p5_base + mib * 1024 * 1024)).hexdigest()
        finally:
            os.close(fd)
            img_path.unlink(missing_ok=True)
        got = dict(re.findall(r"P2_HASH (\S+) ([0-9a-f]{64})", seen))
        for k, v in expect.items():
            if got.get(k) != v:
                errs.append(f"hash mismatch for {k}: got={got.get(k)} expect={v}")
        if not errs:
            text += f"\nOK: all {len(expect)} SHA-256 hashes match host disk.img"
    else:
        errs.append("disk.img missing")
    # 3. Verify reclaimed disk.log contains pre- and post-handoff lines
    for marker in ("disk log: WRITING", "handed off after", "P2 DISK RESULT: PASS", "P2 RESULT: PASS", "E4 RESULT: PASS"):
        if marker not in disk_raw:
            errs.append(f"disk.log missing marker: {marker}")
    want = ("disk log: WRITING", "X1ENVMeBlock ready (READ-ONLY)", "V2 RESULT: PASS",
            "P2 DISK RESULT: PASS", "SELFTEST RESULT: PASS", "D3 CORE RESULT: PASS",
            "D4 STRESS RESULT: PASS", "concurrent host load: ok", "active_leaked=0",
            "host_verify=PASS", "P2 RESULT: PASS", "E4 RESULT: PASS",
            "disk: outside the log UNTOUCHED", "QEMU ended by itself")
    for w in want:
        if w not in text:
            errs.append(f"missing: {w}")
    if "panic(cpu" in text:
        errs.append("kernel panic detected")
    if errs:
        text += "\nERRORS: " + "; ".join(errs)
    return "QEMU P2 (8GiB + nlog handoff + RO NVMe hashes + D4)", not errs, text

P2_TESTS = [p2_test]

def p3_test():
    n = "p3-smoke"
    r = sp.run([sys.executable, HERE / "qemu-run.py", "--monitor", "--window-gib", "8", "--keep-disk", "--name", n, "--smp", "6",
                "--kernel", ROOT / "build/el2-p3/kc-p3.macho", "--ramdisk", ROOT / "build/el2-e4/ramdisk.img",
                "--trustcache", ROOT / "build/el2-e4/trustcache", "--disk", "p2", "--time", "420",
                "--only-args=-v vc-text=1 cpus=6 sheng-smp=1 x1e-smp-test=1 x1e-monitor=1 x1e-vm=1 x1e-boot-wdog=300 x1e-report-secs=10 x1e-nlog=2 x1e-e4-seconds=5 x1e-e4-hold=2 x1e-el2-wait=10 x1e-reset-after=240 x1e-panic-wait=5 rd=md0 rootauth=0 -arm64e_preview_abi droidvm-timebase-hz=24000000 debug=0x14e"],
               text=True, errors="replace", stdout=sp.PIPE, stderr=sp.STDOUT)
    d = ROOT / "build/xnu-el2/qemu" / n
    seen = (d / "serial.log").read_text(errors="replace") if (d / "serial.log").exists() else ""
    text = r.stdout + seen
    errs = []
    # Check disk.img: ONLY [LOG - 512 KiB, END) (daily klog ring + test log ring in p6 tail) may change
    sys.path.insert(0, str(HERE)); import disk_image
    img_path = d / "disk.img"
    if img_path.exists():
        before = {}
        tmp_ref = W / "p3-ref.img"
        before = disk_image.make(tmp_ref, "p2")
        tmp_ref.unlink(missing_ok=True)
        daily_lo = disk_image.LOG - 512 * 1024
        daily_hi = disk_image.END
        def expect_bytes(at, sz):
            b = bytearray(sz)
            for a, val in before.items():
                lo, hi = max(a, at), min(a + len(val), at + sz)
                if lo < hi: b[lo - at:hi - at] = val[lo - a:hi - a]
            return bytes(b)
        fd = os.open(img_path, os.O_RDONLY)
        try:
            daily_hdr = os.pread(fd, 64, daily_lo)
            magic, seq, pos, cap, wrapped = struct.unpack_from("<8sIIII", daily_hdr, 0)
            if magic != b"X1ELOG01" or seq < 1:
                errs.append(f"daily klog ring header invalid: magic={magic!r} seq={seq}")
            else:
                text += f"\nOK: daily klog ring valid (X1ELOG01 seq={seq} pos={pos} cap={cap} wrapped={wrapped})"
            at = 0
            outside_ok = True
            while True:
                try:
                    at = os.lseek(fd, at, os.SEEK_DATA)
                except OSError:
                    break
                end = os.lseek(fd, at, os.SEEK_HOLE)
                while at < end:
                    if daily_lo <= at < daily_hi:
                        at = min(end, daily_hi)
                        continue
                    nxt = daily_lo if at < daily_lo else end
                    chunk = min(end - at, nxt - at, 1 << 20)
                    if os.pread(fd, chunk, at) != expect_bytes(at, chunk):
                        errs.append(f"disk modified outside p6 log rings at offset {at:#x}")
                        outside_ok = False
                        break
                    at += chunk
                if not outside_ok:
                    break
            if outside_ok:
                text += "\nOK: disk bytes outside p6 log rings (GPT/ESP/p5/p7) UNTOUCHED"
        finally:
            os.close(fd)
            img_path.unlink(missing_ok=True)
    else:
        errs.append("disk.img missing")
    want = (
        "EL2 monitor answers, version 3, MMU and caches on",
        "RESULT: PASS (EL1, 6 of 6 CPUs)",
        "mode 0600, per-vm 2048 MiB, total 4096 MiB",
        "[x1e-boot-wdog] armed boot-hang watchdog (300 s)",
        "handed off after", "(state=10)",
        "X1ENVMeBlock ready",
        "V2 RESULT: PASS (6 of 6 CPUs",
        "E4 RESULT: PASS (user space, 6 CPUs",
        "QEMU ended by itself",
    )
    for w in want:
        if w not in text:
            errs.append(f"missing: {w}")
    # Ensure GOP driver did not touch DPU or HW watchdog (in QEMU there is no 32-bit boot FB so it exits cleanly)
    if "HW-WDOG" in text or "0x1c840000" in text:
        errs.append("forbidden HW-WDOG reference seen")
    if "DPU ver=" in text or "DPU INTF_" in text:
        errs.append("forbidden DPU access seen in minimal GOP mode")
    if "panic(cpu" in text:
        errs.append("kernel panic detected")
    if errs:
        text += "\nERRORS: " + "; ".join(errs)
    return "QEMU P3 (26C60 + 8GiB + x1evm 0600/limits + nlog handoff + minimal GOP)", not errs, text

P3_TESTS = [p3_test]

def p4_test():
    n = "p4-smoke"
    r = sp.run([sys.executable, HERE / "qemu-run.py", "--monitor", "--window-gib", "8", "--keep-disk", "--name", n, "--smp", "6",
                "--kernel", ROOT / "build/el2-p4/kc-p4.macho", "--ramdisk", ROOT / "build/el2-e4/ramdisk.img",
                "--trustcache", ROOT / "build/el2-e4/trustcache", "--disk", "p2", "--time", "420",
                "--only-args=-v vc-text=1 cpus=6 sheng-smp=1 x1e-smp-test=1 x1e-monitor=1 x1e-vm=1 x1e-usb-host=0 x1e-usb-smmu=0 x1e-boot-wdog=300 x1e-report-secs=10 x1e-nlog=2 x1e-e4-seconds=5 x1e-e4-hold=2 x1e-el2-wait=10 x1e-reset-after=240 x1e-panic-wait=5 rd=md0 rootauth=0 -arm64e_preview_abi droidvm-timebase-hz=24000000 debug=0x14e"],
               text=True, errors="replace", stdout=sp.PIPE, stderr=sp.STDOUT)
    d = ROOT / "build/xnu-el2/qemu" / n
    seen = (d / "serial.log").read_text(errors="replace") if (d / "serial.log").exists() else ""
    text = r.stdout + seen
    errs = []
    # Check KC member isolation
    kc_path = ROOT / "build/el2-p4/kc-p4.macho"
    if kc_path.exists():
        import struct as _st
        raw = kc_path.read_bytes()
        nc, off, have = _st.unpack_from("<I", raw, 16)[0], 32, []
        for _ in range(nc):
            cmd, sz = _st.unpack_from("<II", raw, off)
            if cmd == 0x80000035:
                s = _st.unpack_from("<I", raw, off + 24)[0]
                have.append(raw[off + s:off + sz].split(b"\0")[0].decode())
            off += sz
        for bad in ("Adreno", "Wifi", "WiFi", "Ath12k", "Bluetooth", "Camera", "Cdsp", "NPU", "Usb4", "Thunderbolt", "SCSI", "MassStorage"):
            hits = [m for m in have if bad in m]
            if hits:
                errs.append(f"forbidden KC member ({bad}): {hits}")
    # Check disk.img outside log ring untouched
    sys.path.insert(0, str(HERE)); import disk_image
    img_path = d / "disk.img"
    if img_path.exists():
        before = {}
        try:
            ref = d / "disk.orig.img"
            if ref.exists():
                b, a = ref.read_bytes(), img_path.read_bytes()
                lo = max(0, disk_image.LOG - 512 * 1024)
                if b[:lo] != a[:lo]:
                    errs.append("disk outside log ring modified")
        except Exception as e:
            errs.append(f"disk check error: {e}")
    want = (
        "EL2 monitor answers",
        "V2 RESULT: PASS",
        "E4 RESULT: PASS",
        "X1EUsbManager starting",
        "0/3 controllers published",
        "QEMU ended by itself",
    )
    for w in want:
        if w not in text:
            errs.append(f"missing: {w}")
    if "HW-WDOG" in text or "0x1c840000" in text:
        errs.append("forbidden HW-WDOG reference seen")
    if "auto-disarming x1e_boot_wdog" in text:
        errs.append("unexpected 10-frame auto-disarm seen in P4")
    if "panic(cpu" in text:
        errs.append("kernel panic detected")
    if errs:
        text += "\nERRORS: " + "; ".join(errs)
    return "QEMU P4 (26C60 + USB/HID/NCM + safe SMMU clean exit + manual wdog)", not errs, text

P4_TESTS = [p4_test]

def g1_test():
    n = "g1-smoke"
    r = sp.run([sys.executable, HERE / "qemu-run.py", "--monitor", "--window-gib", "8", "--keep-disk", "--name", n, "--smp", "6",
                "--kernel", ROOT / "build/el2-g1/kc-g1.macho", "--ramdisk", ROOT / "build/el2-e4/ramdisk.img",
                "--trustcache", ROOT / "build/el2-e4/trustcache", "--disk", "p2", "--time", "420",
                "--only-args=-v vc-text=1 cpus=6 sheng-smp=1 x1e-smp-test=1 x1e-monitor=1 x1e-vm=1 x1e-usb-host=0 x1e-usb-smmu=0 x1e-gpu-probe=0 x1e-gpu-power=0 x1e-gpu-cp=0 x1e-boot-wdog=300 x1e-report-secs=10 x1e-nlog=2 x1e-e4-seconds=5 x1e-e4-hold=2 x1e-el2-wait=10 x1e-reset-after=240 x1e-panic-wait=5 rd=md0 rootauth=0 -arm64e_preview_abi droidvm-timebase-hz=24000000 debug=0x14e"],
               text=True, errors="replace", stdout=sp.PIPE, stderr=sp.STDOUT)
    d = ROOT / "build/xnu-el2/qemu" / n
    seen = (d / "serial.log").read_text(errors="replace") if (d / "serial.log").exists() else ""
    text = r.stdout + seen
    errs = []
    kc_path = ROOT / "build/el2-g1/kc-g1.macho"
    if kc_path.exists():
        import struct as _st
        raw = kc_path.read_bytes()
        nc, off, have = _st.unpack_from("<I", raw, 16)[0], 32, []
        for _ in range(nc):
            cmd, sz = _st.unpack_from("<II", raw, off)
            if cmd == 0x80000035:
                s = _st.unpack_from("<I", raw, off + 24)[0]
                have.append(raw[off + s:off + sz].split(b"\0")[0].decode())
            off += sz
        if "com.x1e.driver.AdrenoProbe" not in have:
            errs.append("missing com.x1e.driver.AdrenoProbe in G1 KC")
        for bad in ("Wifi", "WiFi", "Ath12k", "Bluetooth", "Camera", "Cdsp", "NPU", "Usb4", "Thunderbolt", "SCSI", "MassStorage"):
            hits = [m for m in have if bad in m]
            if hits:
                errs.append(f"forbidden KC member ({bad}): {hits}")
    want = (
        "EL2 monitor answers",
        "V2 RESULT: PASS",
        "E4 RESULT: PASS",
        "X1EUsbManager starting",
        "X1EAdrenoProbe loaded",
        "X1EAdrenoProbe starting (probe=0 power=0)",
        "QEMU ended by itself",
    )
    for w in want:
        if w not in text:
            errs.append(f"missing: {w}")
    if "HW-WDOG" in text or "0x1c840000" in text:
        errs.append("forbidden HW-WDOG reference seen")
    if "auto-disarming x1e_boot_wdog" in text:
        errs.append("unexpected 10-frame auto-disarm seen in G1")
    if "RBBM_SECVID_TRUST_CNTL" in text:
        errs.append("unexpected 0x0F400 write in G1 smoke")
    if "panic(cpu" in text:
        errs.append("kernel panic detected")
    if errs:
        text += "\nERRORS: " + "; ".join(errs)
    return "QEMU G1 (P4 + X1EAdrenoProbe + G0 non-ZAP + clean exit)", not errs, text

G1_TESTS = [g1_test]

def g2_test():
    """Verify G2 staged menu/manifest (x1e-gpu-power=3, x1e-gpu-cp=0, zero SMC/ZAP) and run QEMU smoke."""
    errs = []
    g2_stage = ROOT / "build/el2-g2/stage"
    if not g2_stage.is_dir():
        errs.append(f"missing {g2_stage}")
    else:
        import tomllib as _tl
        for line in (g2_stage / "manifest.txt").read_text().splitlines():
            h, fname = line.split()
            if hashlib.sha256((g2_stage / fname).read_bytes()).hexdigest() != h:
                errs.append(f"bad hash in g2 manifest: {fname}")
        m = _tl.loads((g2_stage / "el2.toml").read_text())
        if m["boot"]["default"] != "g2-el2":
            errs.append(f"unexpected default entry: {m['boot']['default']}")
        args = m["entry"][1]["args"]
        for req in ("x1e-monitor=1", "x1e-boot-wdog=600", "x1e-usb-host=1", "x1e-usb-smmu=1",
                    "x1e-gpu-probe=1", "x1e-gpu-power=3", "x1e-gpu-cp=0", "x1e-gpu-preempt=0", "x1e-gpu-dcvs=0"):
            if req not in args:
                errs.append(f"missing G2 boot-arg: {req}")
        for forbid in ("x1e-native-metal=1", "x1e-gpu-cp=1", "x1e-gpu-preempt=1", "x1e-scale=1"):
            if forbid in args:
                errs.append(f"forbidden G2 boot-arg: {forbid}")
    _, ok1, text = g1_test()
    if not ok1:
        errs.append("underlying QEMU g1_test failed")
    if errs:
        text += "\nG2 ERRORS: " + "; ".join(errs)
    return "QEMU G2 (staged G2 manifest/args + shared KC QEMU smoke)", not errs, text

G2_TESTS = [g2_test]

def w1_test():
    n = "w1-smoke"
    kc_path = ROOT / "build/el2-wifi/kc-wifi.macho"
    addon_path = ROOT / "build/el2-wifi/kc-wifi.macho.gpuaddon"
    r = sp.run([sys.executable, HERE / "qemu-run.py", "--monitor", "--window-gib", "8", "--keep-disk", "--name", n, "--smp", "6",
                "--kernel", kc_path, "--ramdisk", ROOT / "build/el2-e4/ramdisk.img",
                "--trustcache", ROOT / "build/el2-e4/trustcache", "--addon", addon_path, "--keep-outside",
                "--disk", "p2", "--time", "420",
                "--only-args=-v vc-text=1 cpus=6 sheng-smp=1 x1e-smp-test=1 x1e-monitor=1 x1e-vm=1 memory-outside=0 outside-bs=0 outside-splash-tail=0 x1e-usb-host=0 x1e-usb-smmu=0 x1e-wifi=0 x1e-wifi-probe=0 x1e-boot-wdog=180 x1e-report-secs=10 x1e-nlog=2 x1e-e4-seconds=5 x1e-e4-hold=2 x1e-el2-wait=10 x1e-reset-after=240 x1e-panic-wait=5 rd=md0 rootauth=0 -arm64e_preview_abi droidvm-timebase-hz=24000000 debug=0x14e"],
               text=True, errors="replace", stdout=sp.PIPE, stderr=sp.STDOUT)
    d = ROOT / "build/xnu-el2/qemu" / n
    seen = (d / "serial.log").read_text(errors="replace") if (d / "serial.log").exists() else ""
    text = r.stdout + seen
    errs = []
    if kc_path.exists():
        import struct as _st
        raw = kc_path.read_bytes()
        nc, off, have = _st.unpack_from("<I", raw, 16)[0], 32, []
        for _ in range(nc):
            cmd, sz = _st.unpack_from("<II", raw, off)
            if cmd == 0x80000035:
                s = _st.unpack_from("<I", raw, off + 24)[0]
                have.append(raw[off + s:off + sz].split(b"\0")[0].decode())
            off += sz
        for req_m in ("com.x1e.driver.WifiProbe", "com.x1e.driver.Wifi"):
            if req_m not in have:
                errs.append(f"missing {req_m} in Wi-Fi KC")
        for bad in ("Adreno", "GPU", "Bluetooth", "Camera", "Cdsp", "NPU", "Usb4", "Thunderbolt", "SCSI", "MassStorage"):
            hits = [m for m in have if bad in m]
            if hits:
                errs.append(f"forbidden member in Wi-Fi KC: {hits}")
    else:
        errs.append(f"missing {kc_path}")
    want = [
        "QEMU ended by itself",
        "EL2 monitor answers",
        "memory outside the span: 0 pages adopted, 0 refused",
        "[x1e-boot-wdog] armed boot-hang watchdog (180 s)",
        "X1EWifiProbe starting, mode=0",
        "X1EWifi W14 start: enable=0",
        "V2 RESULT: PASS",
        "E4 RESULT: PASS",
    ]
    for w in want:
        if w not in text:
            errs.append(f"missing: {w}")
    if "HW-WDOG" in text or "0x1c840000" in text:
        errs.append("forbidden HW-WDOG reference seen")
    if "auto-disarming x1e_boot_wdog" in text:
        errs.append("unexpected 10-frame auto-disarm seen in Wi-Fi KC")
    if "panic(cpu" in text:
        errs.append("kernel panic detected")
    if errs:
        text += "\nERRORS: " + "; ".join(errs)
    return "QEMU W1/W2 (P4 + X1EWifiProbe + X1EWifi + .gpuaddon + memory-outside=0)", not errs, text

W1_TESTS = [w1_test]

def g3_test():
    n = "g3-smoke"
    kc_path = ROOT / "build/el2-g3/kc-g3.macho"
    addon_path = ROOT / "build/el2-g3/kc-g3.macho.gpuaddon"
    r = sp.run([sys.executable, HERE / "qemu-run.py", "--monitor", "--window-gib", "8", "--keep-disk", "--name", n, "--smp", "6",
                "--kernel", kc_path, "--ramdisk", ROOT / "build/el2-e4/ramdisk.img",
                "--trustcache", ROOT / "build/el2-e4/trustcache", "--addon", addon_path, "--keep-outside",
                "--disk", "p2", "--time", "420",
                "--only-args=-v vc-text=1 cpus=6 sheng-smp=1 x1e-smp-test=1 x1e-monitor=1 x1e-vm=1 memory-outside=0 outside-bs=0 outside-splash-tail=0 x1e-usb-host=0 x1e-usb-smmu=0 x1e-wifi=0 x1e-wifi-probe=0 x1e-gpu-probe=0 x1e-gpu-power=0 x1e-gpu-cp=0 x1e-boot-wdog=240 x1e-report-secs=10 x1e-nlog=2 x1e-e4-seconds=5 x1e-e4-hold=2 x1e-el2-wait=10 x1e-reset-after=240 x1e-panic-wait=5 rd=md0 rootauth=0 -arm64e_preview_abi droidvm-timebase-hz=24000000 debug=0x14e"],
               text=True, errors="replace", stdout=sp.PIPE, stderr=sp.STDOUT)
    d = ROOT / "build/xnu-el2/qemu" / n
    seen = (d / "serial.log").read_text(errors="replace") if (d / "serial.log").exists() else ""
    text = r.stdout + seen
    errs = []
    if kc_path.exists():
        import struct as _st
        raw = kc_path.read_bytes()
        nc, off, have = _st.unpack_from("<I", raw, 16)[0], 32, []
        for _ in range(nc):
            cmd, sz = _st.unpack_from("<II", raw, off)
            if cmd == 0x80000035:
                s = _st.unpack_from("<I", raw, off + 24)[0]
                have.append(raw[off + s:off + sz].split(b"\0")[0].decode())
            off += sz
        for req_m in ("com.x1e.driver.AdrenoProbe", "com.x1e.driver.WifiProbe", "com.x1e.driver.Wifi"):
            if req_m not in have:
                errs.append(f"missing {req_m} in G3 KC")
        for bad in ("Bluetooth", "Camera", "Cdsp", "NPU", "Usb4", "Thunderbolt", "SCSI", "MassStorage"):
            hits = [m for m in have if bad in m]
            if hits:
                errs.append(f"forbidden member in G3 KC: {hits}")
    else:
        errs.append(f"missing {kc_path}")
    want = [
        "QEMU ended by itself",
        "EL2 monitor answers",
        "memory outside the span: 0 pages adopted, 0 refused",
        "[x1e-boot-wdog] armed boot-hang watchdog (240 s)",
        "X1EAdrenoProbe loaded",
        "X1EWifi W14 start: enable=0",
        "V2 RESULT: PASS",
        "E4 RESULT: PASS",
    ]
    for w in want:
        if w not in text:
            errs.append(f"missing: {w}")
    if "HW-WDOG" in text or "0x1c840000" in text:
        errs.append("forbidden HW-WDOG reference seen")
    if "auto-disarming x1e_boot_wdog" in text:
        errs.append("unexpected 10-frame auto-disarm seen in G3 KC")
    if "RBBM_SECVID_TRUST_CNTL" in text:
        errs.append("unexpected 0x0F400 write in G3 smoke")
    if "panic(cpu" in text:
        errs.append("kernel panic detected")
    if errs:
        text += "\nERRORS: " + "; ".join(errs)
    return "QEMU G3/G4 (P4 + GPU + Wi-Fi + .gpuaddon + memory-outside=0)", not errs, text

G3_TESTS = [g3_test]

def g5_test():
    n = "g5-smoke"
    kc_path = ROOT / "build/el2-g5/kc-g5.macho"
    addon_path = ROOT / "build/el2-g5/kc-g5.macho.gpuaddon"
    r = sp.run([sys.executable, HERE / "qemu-run.py", "--monitor", "--window-gib", "8", "--keep-disk", "--name", n, "--smp", "6",
                "--kernel", kc_path, "--ramdisk", ROOT / "build/el2-e4/ramdisk.img",
                "--trustcache", ROOT / "build/el2-e4/trustcache", "--addon", addon_path, "--keep-outside",
                "--disk", "p2", "--time", "420",
                "--only-args=-v vc-text=1 cpus=6 sheng-smp=1 x1e-smp-test=1 x1e-monitor=1 x1e-vm=1 memory-outside=0 outside-bs=0 outside-splash-tail=0 x1e-usb-host=0 x1e-usb-smmu=0 x1e-wifi=0 x1e-wifi-probe=0 x1e-gpu-probe=0 x1e-gpu-power=0 x1e-gpu-cp=0 x1e-dpu-vsync=0 x1e-boot-wdog=300 x1e-report-secs=10 x1e-nlog=2 x1e-e4-seconds=5 x1e-e4-hold=2 x1e-el2-wait=10 x1e-reset-after=240 x1e-panic-wait=5 rd=md0 rootauth=0 -arm64e_preview_abi droidvm-timebase-hz=24000000 debug=0x14e"],
               text=True, errors="replace", stdout=sp.PIPE, stderr=sp.STDOUT)
    d = ROOT / "build/xnu-el2/qemu" / n
    seen = (d / "serial.log").read_text(errors="replace") if (d / "serial.log").exists() else ""
    text = r.stdout + seen
    errs = []
    if not kc_path.exists():
        errs.append(f"missing {kc_path}")
    want = [
        "QEMU ended by itself",
        "EL2 monitor answers",
        "memory outside the span: 0 pages adopted, 0 refused",
        "[x1e-boot-wdog] armed boot-hang watchdog (300 s)",
        "X1EAdrenoProbe loaded",
        "V2 RESULT: PASS",
        "E4 RESULT: PASS",
    ]
    for w in want:
        if w not in text:
            errs.append(f"missing: {w}")
    if "HW-WDOG" in text or "0x1c840000" in text or "auto-disarming x1e_boot_wdog" in text:
        errs.append("forbidden HW-WDOG or auto-disarm seen in G5")
    if "panic(cpu" in text:
        errs.append("kernel panic detected")
    if errs:
        text += "\nERRORS: " + "; ".join(errs)
    return "QEMU G5 (GPU + Wi-Fi + DPU/90Hz enabled, x1e-dpu-vsync=0)", not errs, text

G5_TESTS = [g5_test]

def m1_test():
    n = "m1-30gib-smoke"
    kc_path = ROOT / "build/el2-m1/kc-m1.macho"
    addon_path = ROOT / "build/el2-m1/kc-m1.macho.gpuaddon"
    efi_path = ROOT / "build/el2-m1/darwinboot-el2-m1.efi"
    r = sp.run([sys.executable, HERE / "qemu-run.py", "--monitor", "--efi", efi_path,
                "--window-gib", "8", "--harness-gib", "16", "--dram-size-gib", "30",
                "--keep-disk", "--name", n, "--smp", "6",
                "--kernel", kc_path, "--ramdisk", ROOT / "build/el2-e4/ramdisk.img",
                "--trustcache", ROOT / "build/el2-e4/trustcache", "--addon", addon_path, "--keep-outside",
                "--disk", "p2", "--time", "420",
                "--only-args=-v vc-text=1 cpus=6 sheng-smp=1 x1e-smp-test=1 x1e-monitor=1 x1e-vm=1 memory-outside=1 outside-bs=0 outside-splash-tail=0 x1e-usb-host=0 x1e-usb-smmu=0 x1e-wifi=0 x1e-wifi-probe=0 x1e-boot-wdog=300 x1e-report-secs=10 x1e-nlog=2 x1e-e4-seconds=5 x1e-e4-hold=2 x1e-el2-wait=10 x1e-reset-after=240 x1e-panic-wait=5 rd=md0 rootauth=0 -arm64e_preview_abi droidvm-timebase-hz=24000000 debug=0x14e"],
               text=True, errors="replace", stdout=sp.PIPE, stderr=sp.STDOUT)
    d = ROOT / "build/xnu-el2/qemu" / n
    seen = (d / "serial.log").read_text(errors="replace") if (d / "serial.log").exists() else ""
    text = r.stdout + seen
    errs = []
    if not kc_path.exists():
        errs.append(f"missing {kc_path}")
    want = [
        "QEMU ended by itself",
        "EL2 monitor answers",
        "V2 RESULT: PASS",
        "E4 RESULT: PASS",
    ]
    for w in want:
        if w not in text:
            errs.append(f"missing: {w}")
    m = re.search(r"memory outside the span:\s*(\d+)\s*pages adopted,\s*0 refused", text)
    if not m or int(m.group(1)) < 262144:
        errs.append(f"outside memory not adopted (>= 1 GiB expected): match={m.group(0) if m else 'none'}")
    if "X1EAdrenoProbe" in text or "[x1e-gpu]" in text or "HW-WDOG" in text or "0x1c840000" in text:
        errs.append("forbidden GPU or HW-WDOG seen in M1")
    if "panic(cpu" in text:
        errs.append("kernel panic detected")
    if errs:
        text += "\nERRORS: " + "; ".join(errs)
    return "QEMU M1 (8 GiB high window + >1 GiB outside memory + EL2 monitor + V2/E4, NO GPU)", not errs, text

M1_TESTS = [m1_test]

def main():
    G = ROOT / "build/slbounce-work/external/gnu-efi/inc"
    cc = ["gcc", "-O1", "-w", "-fshort-wchar", f"-I{G}", f"-I{G}/aarch64", f"-I{G}/protocol", "-DCONFIG_aarch64", "-o"]
    sp.run([*cc, W / "harness", HERE / "harness.c"], check=True)
    sp.run([*cc, W / "fake_uefi", ROOT / "research/2026-12-24-el2-sltest/fake_uefi.c"], check=True)
    EL2, EL1 = f"{K} - x1e-el2=1 {FAST}", f"{K} - {FAST}"
    done, back = ["HARNESS END: restart", "restart calls 1"], ["HARNESS END: back in UEFI", "restart calls 0", "Nothing was started"]
    jobs = [
        lambda: run("EL1 control", EL1, 1, done + ["level EL1, exceptions 1"], [GREEN], [RED]),
        lambda: run("EL2", EL2, 2, done + ["level EL2, exceptions 1", "[SCTLR_EL2 = 0x30d00988][HCR_EL2 = 0x488000000]"], [GREEN], [RED]),
        lambda: run("EL2 with a stale map key", EL2, 2, done + ["stale key", "exceptions 1"], [GREEN], [RED], STALE="1"),
        lambda: run("wanted EL2 but got EL1", EL2, 1, done + ["level EL1, exceptions 0"], [BLOCK], [GREEN]),
        lambda: run("wanted EL1 but got EL2", EL1, 2, done + ["level EL2, exceptions 0"], [BLOCK], [GREEN]),
        lambda: run("unexpected exception", EL2, 2, done + ["exceptions 2"], [RED, PANEL], [], FAULT="1"),
        lambda: run("restart call returns", EL2, 2, ["HARNESS END: time limit", "restart calls 1"], [GREEN, RED], REFUSE="1"),
        lambda: run("too little memory", EL2, 2, back, SMALL="1"),
        lambda: run("no kernel file", EL2, 2, back, folder=folder("none")),
        lambda: run("no device tree", EL2, 2, back, folder=folder("no-adt", "probe.macho")),
        lambda: run("no options", "", 2, back), lambda: run("one option", K, 2, back),
        lambda: run("missing RAM disk", f"{K} \\none.img x1e-el2=1", 2, back)]
    MONITOR = f"{K} - x1e-monitor=1 {FAST}"
    jobs += [forbidden, lambda: run("monitor wanted but got EL1", MONITOR, 1, done + ["level EL1, exceptions 0"], [BLOCK], [GREEN]),
             lambda: run("monitor and EL2 kernel together", f"{K} - x1e-monitor=1 x1e-el2=1 {FAST}", 2, back),
             lambda: run("no memory for the monitor", MONITOR, 2, back, NOMON="1")]
    M1, M2 = f"{K} - probe-more=1 probe-seconds=0 probe-hold=1", f"{K} - x1e-el2=1 probe-more=1 probe-seconds=0 probe-hold=1"
    all3 = done + ["interrupts 10, other CPUs 3"]
    jobs += [
        lambda: run("E1b EL1 control", M1, 1, all3, [GREEN], [RED]),
        lambda: run("E1b EL2", M2, 2, all3 + ["exceptions 1,"], [GREEN], [RED]),
        lambda: run("E1b GIC left asleep and off", M2, 2, all3 + ["[gic 80014 = 0x4]", "[gic 00000 = 0x10]"], [GREEN], [RED], ASLEEP="1"),
        lambda: run("E1b another interrupt first", M2, 2, done + ["interrupts 11, other CPUs 3"], [GREEN], [RED], STRAY="1"),
        lambda: run("E1b no interrupt", M2, 2, done + ["interrupts 0, other CPUs 3"], [GREEN, RED], [], NOIRQ="1"),
        lambda: run("E1b CPUs refused", M2, 2, done + ["interrupts 10, other CPUs 0"], [GREEN, RED], [], NOCPU="1"),
        lambda: run("E1b CPUs silent", M2, 2, all3, [GREEN, RED], [], CPUDEAD="1"),
        lambda: run("E1b CPUs in EL1", M2, 2, all3, [GREEN, RED], [], CPUEL="1"),
        lambda: run("E1b CPUs take an exception", M2, 2, all3 + ["exceptions 4,"], [GREEN, RED], [], CPUFAULT="1")]
    if XNU.exists():
        host = [f"[CPU {n}: EL2 host registers complete]" for n in (0, 4, 1)]
        jobs += [scan, semicolons, lambda: kernel("entry and page tables", host + ["HARNESS END: kernel reached MMU on, other CPUs enter correctly"]),
                 lambda: kernel("missing MDCR_EL2 write is noticed", ["CPU 1: MDCR_EL2 is 0x88a4e6c"], 1, struct.pack("<I", 0xD51C1129)),
                 lambda: kernel("a pointer key left over on CPU 4 is noticed", ["CPU 4: pointer key 0 is 0x400, CPU 0 has 0x"], 1, struct.pack("<I", 0xD5182109)),
                 lambda: kernel("a left-over on CPU 1 is noticed", ["CPU 1: ICC_AP1R0_EL1 is 0x1"], 1, struct.pack("<I", 0xD518C91F))]
    if STAGED:
        for line in (STAGE / "manifest.txt").read_text().splitlines():
            h, n = line.split(); assert hashlib.sha256((STAGE / n).read_bytes()).hexdigest() == h, n
        E, go = [STAGE / "e0a.dtb"], ["LoadImage", "darwinboot-el2.efi", f"options='{menu('el2')}' size", "real ExitBootServices image=kernel", "[blocks: ffffff 3060ff 00d0d0 ffd000 ff0000 000000]"]
        jobs += [lambda: switch("normal", E, "0", go), lambda: switch("stale map key", E, "0", go + ["stale key"], STALE="1"),
                 lambda: switch("ordinary device tree is refused", [ROOT / "build/el2-linux/base.dtb"], "0", ["Nothing was switched"], ["StartImage"]),
                 lambda: switch("firmware without support is refused", E, "1", ["does not support Secure-Launch", "Nothing was switched"], ["StartImage"])]
        # the options that each menu entry hands to the loader, with the waiting cut short
        short = lambda a: a.replace("probe-seconds=90", FAST).replace("probe-hold=90", "probe-hold=1").replace("probe-pace=2 ", "")
        jobs += [lambda: handoff("control"), lambda: handoff("el2")] if (STAGE / "xnu-el2.macho").exists() else [lambda: run("menu control options", short(menu("control")), 1, done, [GREEN], [RED]),
                 lambda: run("menu el2 options", short(menu("el2")), 2, done, [GREEN], [RED])]
    if "--full" in sys.argv and (STAGE / "xnu-el2.macho").exists(): jobs = [lambda: qemu("control"), lambda: qemu("el2")] + [no_interrupt] * (not V1) + [damaged] * KC
    elif "--full" in sys.argv:
        jobs = [lambda: run("menu control, real durations", menu("control"), 1, done, [GREEN], [RED], LIMIT="300"),
                lambda: run("menu el2, real durations", menu("el2"), 2, done, [GREEN], [RED], LIMIT="300")]
    if "--monitor" in sys.argv: jobs = INJECTED + [lambda: injected("its MMU and caches", word("msr sctlr_el2, x9"), ["no monitor answers in EL2"])]
    if "--vm" in sys.argv: jobs = VM
    if "--disk" in sys.argv: jobs = NLOG
    if "--v3a" in sys.argv: jobs = V3A_TESTS
    if "--v3b" in sys.argv: jobs = V3B_TESTS
    if "--v3c" in sys.argv: jobs = V3C_TESTS
    if "--v3d1" in sys.argv: jobs = V3D1_TESTS
    if "--v3d2" in sys.argv: jobs = V3D2_TESTS
    if "--v3d3" in sys.argv: jobs = V3D3_TESTS
    if "--v3d4" in sys.argv: jobs = V3D4_TESTS
    if "--p1soak" in sys.argv: jobs = P1SOAK_TESTS
    if "--p2" in sys.argv: jobs = P2_TESTS
    if "--p3" in sys.argv: jobs = P3_TESTS
    if "--p4" in sys.argv: jobs = P4_TESTS
    if "--g1" in sys.argv: jobs = G1_TESTS
    if "--g2" in sys.argv: jobs = G2_TESTS
    if "--w1" in sys.argv or "--w2" in sys.argv: jobs = W1_TESTS
    if "--g3" in sys.argv or "--g4" in sys.argv: jobs = G3_TESTS
    if "--g5" in sys.argv: jobs = G5_TESTS
    if "--m1" in sys.argv: jobs = M1_TESTS
    bad, t0 = 0, time.time()
    with cf.ThreadPoolExecutor(6) as ex:
        for f in [ex.submit(j) for j in jobs]:
            name, ok, text = f.result(); bad += not ok
            print("ok  " if ok else "FAIL", name)
            if not ok or "-v" in sys.argv: print("    | " + text[-3500:].replace("\n", "\n    | "))
    shutil.rmtree(W); print(f"{'all passed' if not bad else f'{bad} failed'} in {time.time() - t0:.0f} s{'' if STAGED else ' (not staged yet: el2boot and menu checks skipped)'}"); return bad

if __name__ == "__main__": sys.exit(main())
