#!/usr/bin/env python3
"""Runs the EL2 kernel in QEMU (virt board, EL2 on, software emulation) and shows its serial console. Local only.
usage: qemu-run.py [--el1 | --monitor] [--name folder] [--smp N] [--time s] [--args "more boot args"] [--gdb] [--no-left-keys] [--kernel Mach-O] [--expect text]
The real loader builds the memory image: harness.c runs it on this machine and writes what it hands to the kernel. QEMU starts from there,
in EL2, with E2H and TGE set. Everything is kept in build/xnu-el2/qemu/<name>: serial.log, exceptions.log.
--monitor (V1): the EL2 monitor that the loader installed runs first and takes every core down to EL1. The boot core reaches it with left-over values in the EL2 registers.
What differs from the target: GIC and serial port addresses, CPU model and CPU numbers, no caches, no firmware left-overs except the boot core's pointer authentication keys.
Success here says something about the kernel, nothing about the switch to EL2 or the target's hardware."""
import argparse, os, pathlib, re, socket, struct, subprocess as sp, sys, time
HERE = pathlib.Path(__file__).resolve().parent; ROOT = HERE.parents[1]; OUT = ROOT / "build/xnu-el2/qemu"
sys.path.insert(0, str(ROOT / "tools/stage1-kernel"))
p = argparse.ArgumentParser(); p.add_argument("--smp", type=int, default=1); p.add_argument("--absent", type=int, default=0, help="this many of the CPUs that the kernel is told about do not exist"); p.add_argument("--name", default="one", help="folder for this run, so that several can run at once"); p.add_argument("--time", type=int, default=50); p.add_argument("--args", default="")
p.add_argument("--gdb", action="store_true"); p.add_argument("--gic", type=int, choices=(3, 4), default=0, help="default: 4 in EL2 like the target's hardware, 3 in EL1 like what Gunyah shows there"); p.add_argument("--el1", action="store_true", help="start in EL1, for the control kernel"); p.add_argument("--monitor", action="store_true", help="V1: the EL1 kernel on top of our own monitor in EL2"); p.add_argument("--break", dest="fault", default="", help="fault injection: this instruction of the monitor (hex) becomes a nop"); p.add_argument("--disk", default="", help="an NVMe disk like the target's for x1e-nlog: good, moved, nodaily, dirty, size, old (disk_image.py)"); p.add_argument("--smmu", action="store_true", help="with --disk: an SMMU in front of the disk that lets nothing pass at first"); p.add_argument("--only-args", default="", help="these boot args and nothing else, plus the serial port"); p.add_argument("--kernel", default=""); p.add_argument("--ramdisk", default="", help="E4: this RAM disk; the kernel is then a collection with a .trustcache next to it"); p.add_argument("--expect", default="")
p.add_argument("--left-keys", action=argparse.BooleanOptionalAction, help="the boot core arrives with pointer authentication keys that an earlier program left, the other cores with their reset values (default in EL2, as on the target)")
p.add_argument("--allow-reboot", action="store_true", help="allow QEMU to actually reset instead of exiting on SYSTEM_RESET")
p.add_argument("--window-gib", type=int, default=4, help="ADT window size in GiB (4 or 8)")
p.add_argument("--keep-disk", action="store_true", help="do not unlink disk.img after the run")
p.add_argument("--trustcache", default="", help="override trustcache path instead of <kernel>.trustcache")
p.add_argument("--addon", default="", help="optional .gpuaddon file to stage alongside xnu.macho (also adds GpuAddon to ADT)")
p.add_argument("--keep-outside", action="store_true", help="keep /chosen/darwinboot-memory-outside in ADT (paired with memory-outside=0 for Wi-Fi <4G DMA)")
p.add_argument("--efi", default="", help="override DarwinBoot-EL2 EFI path (default build/el2-efi/darwinboot-el2.efi)")
p.add_argument("--harness-gib", type=int, default=0, help="override harness conventional memory size in GiB (for M1 high-window outside tests)")
p.add_argument("--dram-size-gib", type=int, default=8, help="ADT /chosen/dram-size in GiB (default 8; 30 for M1)")
p.add_argument("--cpu", default="max,sve=off,sme=off,pauth-impdef=on,cntfrq=19200000"); p.add_argument("-v", action="store_true"); a = p.parse_args(); OUT /= a.name
if a.monitor: a.el1, a.gic, a.left_keys = True, a.gic or 4, True
a.gic = a.gic or (3 if a.el1 else 4); a.left_keys = not a.el1 if a.left_keys is None else a.left_keys
if not a.kernel: a.kernel = ROOT / ("build/xnu-el1m" if a.monitor else "build/xnu-el1c" if a.el1 else "build/xnu-el2") / "build/efi/kernel-x1e.macho"

def parse(d, o=0):
    n, kids = struct.unpack_from("<II", d, o); o += 8; props = []
    for _ in range(n):
        k, l = struct.unpack_from("<32sI", d, o); size = l & 0x7FFFFFFF; props.append([k.rstrip(b"\0").decode(), d[o + 36:o + 36 + size]]); o += 36 + (size + 3 & ~3)
    children = []
    for _ in range(kids): c, o = parse(d, o); children.append(c)
    return [props, children], o
def build(n): return struct.pack("<II", len(n[0]), len(n[1])) + b"".join(struct.pack("<32sI", k.encode(), len(v)) + v + bytes(-len(v) % 4) for k, v in n[0]) + b"".join(map(build, n[1]))
def child(n, name): return next(c for c in n[1] if dict(map(tuple, c[0]))["name"] == name.encode() + b"\0")
def put(n, k, v):
    for q in n[0]:
        if q[0] == k: q[1] = v; return
    n[0].append([k, v])
def node(name, **kw): return [[["name", name.encode() + b"\0"], *([k.replace("__", ",").replace("_", "-"), v] for k, v in kw.items())], []]

def tree():
    from build_x1e_adt import build_adt
    t, _ = parse(build_adt(a.window_gib, for_kc=bool(a.ramdisk), lp_sip0=2 if a.ramdisk else 0, include_addon=bool(a.addon))); chosen, io, cpus = child(t, "chosen"), child(t, "arm-io"), child(t, "cpus")
    if not a.keep_outside: chosen[0] = [q for q in chosen[0] if q[0] != "darwinboot-memory-outside"]
    put(chosen, "dram-size", struct.pack("<Q", a.dram_size_gib << 30)); cpus[1] = cpus[1][:a.smp]
    for i, c in enumerate(cpus[1]): put(c, "reg", struct.pack("<I", i))
    put(io, "ranges", struct.pack("<QQQ", 0, 0x08000000, 0x02000000)); intc = child(io, "intc")
    put(intc, "reg", struct.pack("<QQQQ", 0, 0x10000, 0xA0000, 0xF60000)); put(intc, "redistributor-stride", struct.pack("<Q", 0x40000 if a.gic == 4 else 0x20000))
    io[1] = [intc, node("uart0", compatible=b"arm,pl011\0", reg=struct.pack("<QQ", 0x1000000, 0x1000), AAPL__phandle=struct.pack("<I", 0x77))]
    put(child(t, "defaults"), "serial-device", struct.pack("<I", 0x77)); return build(t)

def symbols(image):
    s = sorted((int(l.split()[0], 16), l.split()[2]) for l in sp.run(["llvm-nm", image], text=True, stdout=sp.PIPE, stderr=sp.DEVNULL).stdout.splitlines() if len(l.split()) == 3 and l.split()[1] in "tTsS")
    import bisect; keys = [x[0] for x in s]
    def name(v):
        i = bisect.bisect_right(keys, v) - 1; return f"{s[i][1]}+0x{v - s[i][0]:x}" if i >= 0 and v - s[i][0] < 0x100000 else hex(v)
    return name

def main():
    OUT.mkdir(parents=True, exist_ok=True); G = ROOT / "build/slbounce-work/external/gnu-efi/inc"
    (OUT / "xnu.macho").write_bytes(pathlib.Path(a.kernel).read_bytes()); (OUT / "xnu.macho.adt").write_bytes(tree())
    if a.addon: (OUT / "xnu.macho.gpuaddon").write_bytes(pathlib.Path(a.addon).read_bytes())
    else: (OUT / "xnu.macho.gpuaddon").unlink(missing_ok=True)
    if a.ramdisk: (OUT / "ramdisk.img").write_bytes(pathlib.Path(a.ramdisk).read_bytes()); (OUT / "xnu.macho.trustcache").write_bytes(pathlib.Path(a.trustcache or (a.kernel + ".trustcache")).read_bytes())
    if not (OUT / "harness").exists() or (OUT / "harness").stat().st_mtime < (HERE / "harness.c").stat().st_mtime:
        sp.run(["gcc", "-O1", "-w", "-fshort-wchar", f"-I{G}", f"-I{G}/aarch64", f"-I{G}/protocol", "-DCONFIG_aarch64", "-o", OUT / "harness", HERE / "harness.c"], check=True)
    args = "-v vc-text=1 cpus=%d %sx1e-reset-after=%d x1e-panic-wait=5 droidvm-timebase-hz=24000000 debug=0x14e %s" % (a.smp, "x1e-monitor=1 " if a.monitor else "" if a.el1 else "x1e-el2=1 ", a.time - 15, a.args)
    args = r"\xnu.macho " + (r"\ramdisk.img" if a.ramdisk else "-") + " serial=1 " + (a.only_args or args); args += " x1e-nlog-ecam=0x3f008000 x1e-nlog-smmu=0x9050000" * bool(a.disk); level = "1" if a.el1 and not a.monitor else "2"
    efi_path = pathlib.Path(a.efi) if a.efi else (ROOT / "build/el2-efi/darwinboot-el2.efi")
    h_gib = max(5, a.harness_gib or (a.window_gib + 1))
    r = sp.run([OUT / "harness", efi_path, OUT, args.strip(), level, OUT / "loader.ppm"], text=True, errors="replace", stdout=sp.PIPE, stderr=sp.STDOUT, env=os.environ | {"KERNEL": "1", "DUMP": str(OUT / "memory.bin"), "WINDOW_GIB": str(h_gib)})
    m = re.search(r"\[dump base=(\w+) size=\w+ entry=(\w+) x0=(\w+)(?: monitor=(\w+))?\]", r.stdout)
    if not m: sys.exit(r.stdout + "\nthe loader did not get as far as the kernel")
    base, entry, x0, where = (int(x or "0", 16) for x in m.groups()); (OUT / "loader.ppm").unlink(missing_ok=True)
    mov = lambda rd, v: "".join(f"mov{'zk'[i > 0]} x{rd}, #{v >> 16 * i & 65535}, lsl #{16 * i}\n" for i in range(4))
    keys = "".join(mov(9, 0x9E3779B97F4A7C15 * (i + 1) & (1 << 64) - 1) + f"msr S3_0_C2_C{1 + i // 4}_{i % 4}, x9\n" for i in range(10)) if a.left_keys else ""  # APIA, APIB, APDA, APDB, APGA: low and high half each
    up = keys + mov(9, 0x488000000) + "msr hcr_el2, x9\nisb\n" + mov(9, entry) + "br x9\n"
    if a.monitor:                                       # what other programs can leave: traps, a time offset, wrong identity, a pending virtual interrupt; then E2H and TGE as the loader sees them
        assert where; junk = {"hstr_el2": 0xFFFF, "cntvoff_el2": 0x123456789, "mdcr_el2": 0x88A4E6C, "cptr_el2": 0x80007FFF, "cnthctl_el2": 0, "vttbr_el2": 0x10080001000, "vpidr_el2": 0x1234, "vmpidr_el2": 0x80000B0B, "mdscr_el1": 0xA001,
            "S3_4_C12_C11_0": 0x5C05, "S3_4_C1_C1_4": (1 << 64) - 1, "S3_4_C1_C1_5": (1 << 64) - 1, "S3_4_C1_C1_6": (1 << 64) - 1, "S3_4_C3_C1_4": (1 << 64) - 1, "S3_4_C3_C1_5": (1 << 64) - 1, "cntv_ctl_el0": 1, "contextidr_el1": 0x77, "vbar_el1": 0xBAD000, "cpacr_el1": 0}
        up = "mov x9, #15\nmsr S3_4_C12_C9_5, x9\nisb\n" + keys + "".join(mov(9, v) + f"msr {r}, x9\n" for r, v in junk.items()) + mov(9, 0x488000000) + "msr hcr_el2, x9\nisb\n" + mov(9, entry) + "br x9\n"
        if a.fault:
            f = OUT / "memory.bin.monitor"; code = f.read_bytes(); words = [struct.pack("<I", int(w, 16)) for w in a.fault.split(",")]; at = [i for i in range(0, 0x4000, 4) if code[i:i + 4] in words]; assert at, "no such instruction in the monitor"
            for i in at: code = code[:i] + struct.pack("<I", 0xD503201F) + code[i + 4:]
            f.write_bytes(code); print(f"{len(at)} instruction(s) of the monitor removed")
    # EL1 as under a hypervisor that traps only SMC: RW, no pointer authentication traps, timers and GIC registers open, FP on.
    # QEMU starts every other core in EL2, so CPU_ON is redirected to "second", which takes that core down to EL1 as well (as Gunyah does).
    el1 = "adr x9, vectors\nmsr vbar_el2, x9\n" + mov(9, 0x30080080000) + "msr hcr_el2, x9\nmsr cntvoff_el2, xzr\nmov x9, #3\nmsr cnthctl_el2, x9\nmov x9, #0x33ff\nmsr cptr_el2, x9\nmov x9, #15\nmsr S3_4_C12_C9_5, x9\n" + mov(9, 0x30D00980) + "msr sctlr_el1, x9\nmov x9, #0x3c5\nmsr spsr_el2, x9\nmsr elr_el2, x17\nisb\neret\n"
    down = mov(17, entry) + el1 + "second: mov x17, x0\nmov x0, xzr\n" + el1 + ".balign 2048\nvectors: .skip 0x400\n" + mov(16, 0xC4000003) + "cmp x0, x16\nb.ne 1f\nmov x3, x2\nadr x2, second\n1: smc #0\nmrs x16, elr_el2\nadd x16, x16, #4\nmsr elr_el2, x16\neret\n"
    pci = (mov(9, 0x3f008000) + "mov w10, #0x10000000\nstr w10, [x9, #16]\nstr wzr, [x9, #20]\nmov w10, #2\nstrh w10, [x9, #4]\ndsb sy\n" if a.disk else "") + (mov(9, 0x9050044) + "mov w10, #0x80100000\nstr w10, [x9]\ndsb sy\n" if a.smmu else "")   # what UEFI does on the target: gives the disk its address
    (OUT / "stub.s").write_text(pci + mov(0, x0) + "mov x1, xzr\nmov x2, xzr\nmov x3, xzr\n" + (down if a.el1 and not a.monitor else up))
    sp.run(["as", "-o", OUT / "stub.o", OUT / "stub.s"], check=True); sp.run(["objcopy", "-O", "binary", OUT / "stub.o", OUT / "stub.bin"], check=True)
    mon = OUT / "monitor"; mon.unlink(missing_ok=True); log = OUT / "serial.log"; log.unlink(missing_ok=True)
    ram_g = f"{37 + max(4, a.window_gib, a.harness_gib)}G"
    cmd = ["qemu-system-aarch64", "-M", "virt,virtualization=on,gic-version=%d,memory-backend=ram,highmem-ecam=off%s" % (a.gic, ",iommu=smmuv3" if a.smmu else ""), "-object", f"memory-backend-ram,id=ram,size={ram_g},reserve=off", "-m", ram_g, "-cpu", a.cpu, "-smp", str(a.smp - a.absent),
           "-accel", "tcg,thread=" + ("multi" if a.smp > 1 else "single"), "-display", "none", "-nodefaults", *([] if a.allow_reboot else ["-no-reboot"]), "-serial", f"file:{log}", "-monitor", f"unix:{mon},server=on,wait=off", "-d", "guest_errors,unimp" + (",int" if a.v else ""), "-D", OUT / "exceptions.log",
           "-device", f"loader,file={OUT / 'memory.bin'},addr={base:#x},force-raw=on", "-device", f"loader,file={OUT / 'stub.bin'},addr=0x48000000,force-raw=on", "-device", "loader,addr=0x48000000,cpu-num=0"] + (["-device", f"loader,file={OUT / 'memory.bin.monitor'},addr={where:#x},force-raw=on"] if a.monitor else []) + (["-drive", f"file={OUT / 'disk.img'},format=raw,if=none,id=d", "-device", "nvme,drive=d,serial=x,addr=1"] if a.disk else []) + (["-gdb", f"unix:{OUT / 'gdb'},server=on,wait=off"] if a.gdb else [])
    if a.disk: sys.path.insert(0, str(HERE)); import disk_image; before = disk_image.make(OUT / "disk.img", a.disk); old = disk_image.log(OUT / "disk.img")
    t0 = time.time(); q = sp.Popen(cmd, stdout=sp.PIPE, stderr=sp.STDOUT, text=True); state = ""; panic = None
    while time.time() - t0 < a.time and q.poll() is None:
        time.sleep(0.25); seen = log.read_text(errors="replace") if log.exists() else ""
        if panic is None and "panic(cpu" in seen: panic = time.time()
        if a.expect and a.expect in seen: break
    ended = q.poll() is not None
    if panic and ended: print(f"the panic stayed on the screen for {time.time() - panic:.0f} s")
    if not ended:
        mon_sz = (OUT / "memory.bin.monitor").stat().st_size if (a.monitor and (OUT / "memory.bin.monitor").exists()) else 0x26000
        s = socket.socket(socket.AF_UNIX); s.connect(str(mon)); s.settimeout(3); (OUT / "after.bin").unlink(missing_ok=True); s.sendall((f"stop\npmemsave {where:#x} {mon_sz:#x} \"{OUT / 'after.bin'}\"\npmemsave 0x880000000 {3072 * 4 * 200} \"{OUT / 'screen.bin'}\"\n" if a.monitor else "").encode() + b"info registers\nquit\n")
        try:
            while (b := s.recv(65536)): state += b.decode(errors="replace")
        except OSError: pass
    try: q.wait(10)
    except sp.TimeoutExpired: q.kill()
    if a.monitor and (OUT / "after.bin").exists():
        d = (OUT / "after.bin").read_bytes(); e = struct.unpack_from("<4Q", d, 0x4020); slots = [struct.unpack_from("<5Q", d, 0x5000 + 64 * i) for i in range(16)]
        report = "monitor: times entered / SMCs / HVCs per core: " + ", ".join(f"{i}: {s[2]}/{s[3]}/{s[4]}" for i, s in enumerate(slots) if s[2])
        if any(e): report += f"\nmonitor: FAULT vector {e[0] >> 32}, MPIDR 0x{e[0] & 0xFFFFFFFF:x}, ESR 0x{e[1]:x}, ELR 0x{e[2]:x}, FAR 0x{e[3]:x}"
        if any(e):                                      # do the squares on the screen say the same?
            px = (OUT / "screen.bin").read_bytes(); bits = [[px[(40 + r * 32 + 12) * 12288 + (40 + c * 20 + c // 4 * 8 + 8) * 4:][:3] == b"\xff\xff\xff" for c in range(64)] for r in range(4)]
            report += "\nmonitor: the screen " + ("shows the same" if [int("".join(str(int(b)) for b in r), 2) for r in bits] == list(e) else "DIFFERS")
    else: report = ""
    text = log.read_text(errors="replace") if log.exists() else ""; name = symbols(a.kernel)
    print(text[-9000:]); print("-" * 20, f"\n{time.time() - t0:.0f} s, {'QEMU ended by itself (kernel asked for a restart)' if ended else 'stopped by this script'}; {len(text.splitlines())} lines in {log.relative_to(ROOT)}")
    if report: print(report)
    if a.disk:
        d = disk_image.log(OUT / "disk.img"); (OUT / "disk.log").unlink(missing_ok=True); print("disk: outside the log", "UNTOUCHED" if disk_image.untouched(OUT / "disk.img", before) else "CHANGED", "/ the log's place", "unchanged" if d == old else "written")
        if d != old: (OUT / "disk.raw").write_bytes(d); print(sp.run([sys.executable, HERE / "fetch-log.py", "--raw", OUT / "disk.raw", OUT / "disk.log"], text=True, stdout=sp.PIPE, stderr=sp.STDOUT).stdout.strip())
        if not a.keep_disk: (OUT / "disk.img").unlink()
    if state:
        r = dict(re.findall(r"\b(PC|X\d\d|SP)=([0-9a-f]{16})", state)); print("stopped at", name(int(r.get("PC", "0"), 16)), "called from", name(int(r.get("X30", "0"), 16) & 0x7FFFFFFFFF | 0xFFFFFF8000000000), re.findall(r"PSTATE=\w+ \S+ \S+", state)[:1])
    if q.stdout: print(q.stdout.read()[-1500:])
    return 0 if not a.expect or a.expect in text else 1
sys.exit(main())
