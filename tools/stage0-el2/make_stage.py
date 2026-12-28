#!/usr/bin/env python3
"""Build the staging folder for step E1a, E1b, E2, E3 or E4. Local only; touches no device.
usage: make_stage.py <fresh copy of the live menu> <e1a|e1b|e2|e3|e4|e4l|v1|v2>
Two menus come out, each the live one plus a single entry that starts by itself:
  control.toml  loader and probe started directly, in EL1
  el2.toml      the same files, through el2boot.efi
E2 (one CPU) and E3 (all twelve) start XNU instead of the probe: control.toml the EL1 control kernel, el2.toml the EL2 kernel. Both come from the same source and
differ only by patches/xnu-el2/0001-native-el2.patch and patches/drivers-el2/0002-native-el2.patch.
E4 goes on from E3's test into user space: the kernels are the collections of build_e4_kc.py, with the RAM disk and trust cache of build_e4_ramdisk.py.
e4 has 2 minutes of load, e4l 30 minutes (without x1e-reset-after, whose limit is 10 minutes: if that run hangs, only the power button helps).
v1 is E4's test on the EL1 kernel of build/xnu-el1m: el2.toml with our monitor in EL2 (x1e-monitor=1), control.toml the same kernel under Gunyah.
v2 adds the virtual machines to el2.toml (x1e-vm=2: the test on all cores, then machines on every core next to the load in user space); control.toml is as in v1.
All of them write the console to 512 KiB of the SSD (x1e-nlog=2, osfmk/arm/x1e_nlog.h); fetch-log.py reads it afterwards."""
import hashlib, pathlib, struct, subprocess, sys, tomllib
ROOT = pathlib.Path(__file__).resolve().parents[2]
B, E0A, STAGE = ROOT / "build/el2-e1a", ROOT / "build/el2-e0a-stage", ROOT / "build/el2-e1a-stage"
sha = lambda b: hashlib.sha256(b).hexdigest()
# the three files that already worked on the target in E0a
PINNED = {"el2boot.efi": "31a2c04d76513816160a1930c32bf36d5a458ddab6aa475daddcd3043b6ee3c7", "tcblaunch-1.exe": "885c62b80b14567c7b67aa547fe8bee1a09dc5214bf3f7c995fdcd1d45b76564",
          "e0a.dtb": next(l.split()[0] for l in (E0A / "manifest.txt").read_text().splitlines() if l.endswith(" e0a.dtb"))}
FILES = {n: E0A / n for n in PINNED} | {"darwinboot-el2.efi": ROOT / "build/el2-efi/darwinboot-el2.efi", "probe.macho": B / "probe.macho", "probe.macho.adt": B / "probe.macho.adt"}
D = r"\\EFI\\UniXNU\\EL2B" + r"\\"
STEP = sys.argv[2]
XNU = {"xnu-el1.macho": ROOT / "build/xnu-el1c/build/efi/kernel-x1e.macho", "xnu-el2.macho": ROOT / "build/xnu-el2/build/efi/kernel-x1e.macho"}
V1 = STEP in ("v1", "v2", "v3", "v3a", "v3b", "v3c", "v3d1", "v3d2", "v3d3", "v3d4", "p1base", "p1opt", "p1soak", "p2", "p3", "p4", "g1", "g2", "w1", "w2", "g3", "g3nw", "g4", "g5", "m1"); E4 = STEP in ("e4", "e4l", "v1", "v2", "v3", "v3a", "v3b", "v3c", "v3d1", "v3d2", "v3d3", "v3d4", "p1base", "p1opt", "p1soak", "p2"); KCS = ROOT / "build/el2-e4"
V3A = STEP == "v3a"
V3B = STEP == "v3b"
V3C = STEP == "v3c"
V3D1 = STEP == "v3d1"
V3D2 = STEP == "v3d2"
V3D3 = STEP == "v3d3"
V3D4 = STEP == "v3d4"
P1BASE = STEP == "p1base"
P1OPT = STEP == "p1opt"
P1SOAK = STEP == "p1soak"
P2 = STEP == "p2"
P3 = STEP == "p3"
P4 = STEP == "p4"
G1 = STEP == "g1"
G2 = STEP == "g2"
W1 = STEP == "w1"
W2 = STEP == "w2"
G3 = STEP == "g3"
G3NW = STEP == "g3nw"
G4 = STEP == "g4"
G5 = STEP == "g5"
M1 = STEP == "m1"
E3 = "-v vc-text=1 cpus=12 sheng-smp=1 x1e-smp-test=1 x1e-smp-first=4 x1e-smp-trace=200 x1e-smp-freeze=15000 slto_us=3000000 tlto_us=3000000 x1e-setway=2 x1e-el2-wait=60"
USER = "rd=md0 rootauth=0 -arm64e_preview_abi droidvm-timebase-hz=24000000 debug=0x14e"
OPTS = {"e1a": "probe-seconds=90", "e1b": "probe-more=1 probe-pace=2 probe-seconds=0 probe-hold=90",
        "e2": "-v vc-text=1 cpus=1 x1e-el2-wait=60 x1e-reset-after=110 x1e-panic-wait=20 droidvm-timebase-hz=24000000 debug=0x14e",
        "e3": f"{E3} x1e-reset-after=200 x1e-panic-wait=20 droidvm-timebase-hz=24000000 debug=0x14e",
        "e4": f"{E3} x1e-reset-after=420 x1e-panic-wait=60 {USER} x1e-e4-seconds=120 x1e-e4-hold=90",
        "e4l": f"{E3} x1e-panic-wait=300 {USER} x1e-e4-seconds=1800 x1e-e4-hold=600"}; OPTS["v1"] = OPTS["v2"] = OPTS["v3"] = OPTS["e4"] + " x1e-nlog=2"; OPTS["p1base"] = OPTS["p1opt"] = f"-v vc-text=1 cpus=12 sheng-smp=1 x1e-smp-test=1 x1e-smp-first=4 slto_us=3000000 tlto_us=3000000 x1e-setway=2 x1e-el2-wait=60 x1e-reset-after=240 x1e-panic-wait=60 {USER} x1e-e4-seconds=5 x1e-e4-hold=5 x1e-nlog=2"; OPTS["p1soak"] = f"-v vc-text=1 cpus=12 sheng-smp=1 x1e-smp-test=1 x1e-smp-first=4 slto_us=3000000 tlto_us=3000000 x1e-setway=2 x1e-el2-wait=60 x1e-panic-wait=120 {USER} x1e-e4-seconds=0 x1e-e4-hold=10 x1e-nlog=2 x1e-report-secs=60 x1e-smmu-dump=1"; OPTS["p2"] = f"-v vc-text=1 cpus=12 sheng-smp=1 x1e-smp-test=1 x1e-smp-first=4 slto_us=3000000 tlto_us=3000000 x1e-setway=2 x1e-el2-wait=60 x1e-reset-after=600 x1e-panic-wait=60 {USER} x1e-e4-seconds=30 x1e-e4-hold=10 x1e-nlog=2 x1e-report-secs=15 x1e-p2=1 x1e-p2-read-mib=4096"; OPTS["p3"] = "-v vc-text=1 cpus=12 sheng-smp=1 x1e-setway=2 rootauth=0 amfi_get_out_of_my_way=1 lp-sip0=2050 droidvm-display-hz=60 droidvm-timebase-hz=24000000 ca-free-wakeup=1 ca-triple-buffer=1 x1e-panic-wait=60 x1e-boot-wdog=300 x1e-hid-irq=2 x1e-report-secs=60 k27-deny-exec=/usr/libexec/mobileactivationd,/usr/libexec/ospredictiond"; OPTS["p4"] = OPTS["p3"].replace("x1e-boot-wdog=300", "x1e-boot-wdog=600") + " x1e-usb-host=1 x1e-usb-smmu=1"; OPTS["g1"] = OPTS["p4"] + " x1e-gpu-probe=1 x1e-gpu-power=2 x1e-gpu-cp=0 x1e-gpu-preempt=0"; OPTS["g2"] = OPTS["p4"] + " x1e-gpu-probe=1 x1e-gpu-power=3 x1e-gpu-cp=0 x1e-gpu-preempt=0 x1e-gpu-dcvs=0"; OPTS["w1"] = OPTS["p4"].replace("x1e-boot-wdog=600", "x1e-boot-wdog=180") + " memory-outside=0 outside-bs=0 outside-splash-tail=0 x1e-wifi=0 x1e-wifi-probe=1"; OPTS["w2"] = OPTS["p4"].replace("x1e-boot-wdog=600", "x1e-boot-wdog=540") + " memory-outside=0 outside-bs=0 outside-splash-tail=0 x1e-wifi=1 x1e-wifi-probe=0 x1e-wifi-bufpool-mib=8 x1e-wifi-aj=2 x1e-wifi-irq=1"; OPTS["g3"] = OPTS["p4"].replace("x1e-boot-wdog=600", "x1e-boot-wdog=240") + " memory-outside=0 outside-bs=0 outside-splash-tail=0 x1e-wifi=1 x1e-wifi-probe=0 x1e-wifi-bufpool-mib=8 x1e-wifi-aj=2 x1e-wifi-irq=1 x1e-gpu-probe=1 x1e-gpu-power=3 x1e-gpu-cp=1 x1e-gpu-preempt=0 x1e-gpu-dcvs=0"; OPTS["g3nw"] = OPTS["p4"].replace("x1e-boot-wdog=600", "x1e-boot-wdog=240") + " x1e-gpu-probe=1 x1e-gpu-power=3 x1e-gpu-cp=1 x1e-gpu-preempt=0 x1e-gpu-dcvs=0"; OPTS["g4"] = OPTS["p4"].replace("x1e-boot-wdog=600", "x1e-boot-wdog=300") + " memory-outside=0 outside-bs=0 outside-splash-tail=0 x1e-wifi=1 x1e-wifi-probe=0 x1e-wifi-bufpool-mib=8 x1e-wifi-aj=2 x1e-wifi-irq=1 x1e-gpu-probe=1 x1e-gpu-power=3 x1e-gpu-cp=1 x1e-gpu-preempt=0 x1e-gpu-dcvs=1 x1e-gpu-irq=1 x1e-native-metal=1 x1e-fb-bgra=1 x1e-gpu-va-gib=7 x1e-gpu-llcc=1 x1e-gpu-pt-wb=1 x1e-gpu-actlr=0x303"; OPTS["g5"] = OPTS["g4"].replace("droidvm-display-hz=60", "droidvm-display-hz=90") + " x1e-dpu-smmu-probe=1 x1e-dpu-flip=2 x1e-dpu-irq=2 x1e-dpu-90hz=2 x1e-relbuf-info=1 x1e-surface-fence=1"; OPTS["m1"] = OPTS["p4"].replace("x1e-boot-wdog=600", "x1e-boot-wdog=300") + " memory-outside=1 outside-bs=0 outside-splash-tail=0 x1e-wifi=1 x1e-wifi-probe=0 x1e-wifi-bufpool-mib=8 x1e-wifi-aj=2 x1e-wifi-irq=1"; OPTS["v3a"] = f"-v vc-text=1 cpus=12 sheng-smp=1 x1e-smp-test=1 x1e-smp-first=4 slto_us=3000000 tlto_us=3000000 x1e-setway=2 x1e-el2-wait=60 x1e-reset-after=540 x1e-panic-wait=60 {USER} x1e-e4-seconds=120 x1e-e4-hold=15 x1e-nlog=2"; OPTS["v3b"] = OPTS["v3c"] = OPTS["v3d1"] = OPTS["v3d2"] = OPTS["v3d3"] = OPTS["v3d4"] = f"-v vc-text=1 cpus=12 sheng-smp=1 x1e-smp-test=1 x1e-smp-first=4 slto_us=3000000 tlto_us=3000000 x1e-setway=2 x1e-el2-wait=60 x1e-reset-after=580 x1e-panic-wait=60 {USER} x1e-e4-seconds=120 x1e-e4-hold=15 x1e-nlog=2"; OPTS = OPTS[STEP]     # E1b has more to photograph
MENUS = {"control": (f"{STEP.upper()} CONTROL (EL1 probe, restarts by itself)", "darwinboot-el2.efi", f"{D}probe.macho - {OPTS}"),
         "el2": (f"{STEP.upper()} EL2 PROBE (restarts by itself)", "el2boot.efi", f"el2boot.efi {D}tcblaunch-1.exe {D}darwinboot-el2.efi {D}probe.macho - x1e-el2=1 {OPTS}")}

if E4:
    P2KC = ROOT / "build/el2-p2/kc-p2.macho"
    XNU = {"xnu-el1.macho": P2KC if P2 else KCS / ("kc-el1m.macho" if V1 else "kc-el1c.macho"), "xnu-el2.macho": P2KC if P2 else KCS / ("kc-el1m.macho" if V1 else "kc-el2.macho")}
    RD = KCS / ("ramdisk-p2.img" if P2 else "ramdisk-p1soak.img" if P1SOAK else "ramdisk-v3d4.img" if V3D4 else "ramdisk-v3d3.img" if V3D3 else "ramdisk-v3d2.img" if V3D2 else "ramdisk-v3d1.img" if V3D1 else "ramdisk-v3c.img" if V3C else "ramdisk-v3b.img" if V3B else "ramdisk-v3a.img" if V3A else "ramdisk.img")
    TC = KCS / ("trustcache-p2" if P2 else "trustcache-p1soak" if P1SOAK else "trustcache-v3d4" if V3D4 else "trustcache-v3d3" if V3D3 else "trustcache-v3d2" if V3D2 else "trustcache-v3d1" if V3D1 else "trustcache-v3c" if V3C else "trustcache-v3b" if V3B else "trustcache-v3a" if V3A else "trustcache")
    FILES |= {n + ".adt": pathlib.Path(f"{k}.adt") for n, k in XNU.items()} | {n + ".trustcache": TC for n in XNU} | {"ramdisk.img": RD}
if P3:
    P3KC = ROOT / "build/el2-p3/kc-p3.macho"
    XNU = {"xnu-el1.macho": P3KC, "xnu-el2.macho": P3KC}
    FILES |= {n + ".adt": pathlib.Path(f"{k}.adt") for n, k in XNU.items()} | {n + ".trustcache": pathlib.Path(f"{k}.trustcache") for n, k in XNU.items()}
if P4:
    P4KC = ROOT / "build/el2-p4/kc-p4.macho"
    XNU = {"xnu-el1.macho": P4KC, "xnu-el2.macho": P4KC}
    FILES |= {n + ".adt": pathlib.Path(f"{k}.adt") for n, k in XNU.items()} | {n + ".trustcache": pathlib.Path(f"{k}.trustcache") for n, k in XNU.items()}
if G1 or G2 or G3NW:
    G1KC = ROOT / "build/el2-g1/kc-g1.macho"
    XNU = {"xnu-el1.macho": G1KC, "xnu-el2.macho": G1KC}
    FILES |= {n + ".adt": pathlib.Path(f"{k}.adt") for n, k in XNU.items()} | {n + ".trustcache": pathlib.Path(f"{k}.trustcache") for n, k in XNU.items()}
if W1 or W2:
    WKC = ROOT / "build/el2-wifi/kc-wifi.macho"
    XNU = {"xnu-el1.macho": WKC, "xnu-el2.macho": WKC}
    FILES |= {n + ".adt": pathlib.Path(f"{k}.adt") for n, k in XNU.items()} | {n + ".trustcache": pathlib.Path(f"{k}.trustcache") for n, k in XNU.items()} | {n + ".gpuaddon": pathlib.Path(f"{k}.gpuaddon") for n, k in XNU.items()}
if G3 or G4:
    G3KC = ROOT / "build/el2-g3/kc-g3.macho"
    XNU = {"xnu-el1.macho": G3KC, "xnu-el2.macho": G3KC}
    FILES |= {n + ".adt": pathlib.Path(f"{k}.adt") for n, k in XNU.items()} | {n + ".trustcache": pathlib.Path(f"{k}.trustcache") for n, k in XNU.items()} | {n + ".gpuaddon": pathlib.Path(f"{k}.gpuaddon") for n, k in XNU.items()}
if G5:
    G5KC = ROOT / "build/el2-g5/kc-g5.macho"
    XNU = {"xnu-el1.macho": G5KC, "xnu-el2.macho": G5KC}
    FILES |= {n + ".adt": pathlib.Path(f"{k}.adt") for n, k in XNU.items()} | {n + ".trustcache": pathlib.Path(f"{k}.trustcache") for n, k in XNU.items()} | {n + ".gpuaddon": pathlib.Path(f"{k}.gpuaddon") for n, k in XNU.items()}
if M1:
    M1KC = ROOT / "build/el2-m1/kc-m1.macho"
    FILES["darwinboot-el2.efi"] = ROOT / "build/el2-m1/darwinboot-el2-m1.efi"
    XNU = {"xnu-el1.macho": M1KC, "xnu-el2.macho": M1KC}
    FILES |= {n + ".adt": pathlib.Path(f"{k}.adt") for n, k in XNU.items()} | {n + ".trustcache": pathlib.Path(f"{k}.trustcache") for n, k in XNU.items()} | {n + ".gpuaddon": pathlib.Path(f"{k}.gpuaddon") for n, k in XNU.items()}
if STEP in ("e2", "e3", "e4", "e4l", "v1", "v2", "v3", "v3a", "v3b", "v3c", "v3d1", "v3d2", "v3d3", "v3d4", "p1base", "p1opt", "p1soak", "p2", "p3", "p4", "g1", "g2", "w1", "w2", "g3", "g3nw", "g4", "g5", "m1"):
    FILES |= XNU; N = {"e2": "1 CPU", "e3": "12 CPUs", "e4": "12 CPUs, user space", "e4l": "12 CPUs, user space, 30 minutes", "v1": "12 CPUs, user space", "v2": "12 CPUs, virtual machines", "v3": "12 CPUs, V3 timer+vGIC+mvCPU", "v3a": "12 CPUs, V3-A Linux VM", "v3b": "12 CPUs, V3-B offline containers", "v3c": "12 CPUs, V3-C docker over vsock", "v3d1": "12 CPUs, D1 hardened 4-vCPU docker", "v3d2": "12 CPUs, D2 concurrent vsock/portfwd", "v3d3": "12 CPUs, D3 virtio-blk + virtio-fs", "v3d4": "12 CPUs, D4 stress & perf baseline", "p1base": "12 CPUs, P1-a sync benchmark", "p1opt": "12 CPUs, P1-b lock-free benchmark", "p1soak": "12 CPUs, P1-b 30-min soak + SMMU dump", "p2": "12 CPUs, P2 read-only NVMe + 8GiB + D4", "p3": "12 CPUs, P3 minimal APFS desktop", "p4": "12 CPUs, P4 USB desktop", "g1": "12 CPUs, G1 read-only GPU probe", "g2": "12 CPUs, G2 GMU+HFI+GX power (no CP/ZAP)", "w1": "12 CPUs, W1 read-only Wi-Fi PCIe4+<4G+addon probe", "w2": "12 CPUs, W2 WCN7850 Wi-Fi desktop", "g3": "12 CPUs, G3 non-ZAP + CP/SQE + Wi-Fi", "g3nw": "12 CPUs, G3 non-ZAP + CP/SQE (no Wi-Fi)", "g4": "12 CPUs, G4 NativeAdrenoMetalV2 60Hz + Wi-Fi", "g5": "12 CPUs, G5 DPU flip + 90Hz + Metal + Wi-Fi", "m1": "12 CPUs, M1 ~30GiB outside memory + Wi-Fi (no GPU)"}[STEP]; DISK = f"{D}ramdisk.img" if E4 else "-"
    MENUS = {"control": (f"{STEP.upper()} CONTROL XNU (EL1, {N}, restarts by itself)", "darwinboot-el2.efi", f"{D}xnu-el1.macho {DISK} {OPTS}"),
             "el2": (f"{STEP.upper()} XNU IN {'EL1 ON OUR MONITOR' if V1 else 'EL2'} ({N}{'' if (P3 or P4 or G1 or G2 or W1 or W2 or G3 or G3NW or G4 or G5 or M1) else ', restarts by itself'})", "el2boot.efi", f"el2boot.efi {D}tcblaunch-1.exe {D}darwinboot-el2.efi {D}xnu-el2.macho {DISK} {'x1e-monitor=1' if V1 else 'x1e-el2=1'} {OPTS}{' x1e-vm=2' * (STEP in ('v2', 'v3'))}{' x1e-vm=1' * (P1BASE or P1OPT)}{' x1e-vm=1 x1e-vmm=8 x1e-vmm-cpus=4 x1e-soak-seconds=1800' * P1SOAK}{' x1e-vm=1 x1e-vmm=1 x1e-vmm-cpus=2' * V3A}{' x1e-vm=1 x1e-vmm=2 x1e-vmm-cpus=2' * V3B}{' x1e-vm=1 x1e-vmm=3 x1e-vmm-cpus=2' * V3C}{' x1e-vm=1 x1e-vmm=4 x1e-vmm-cpus=4' * V3D1}{' x1e-vm=1 x1e-vmm=5 x1e-vmm-cpus=4' * V3D2}{' x1e-vm=1 x1e-vmm=6 x1e-vmm-cpus=4' * V3D3}{' x1e-vm=1 x1e-vmm=7 x1e-vmm-cpus=4' * (V3D4 or P2)}")}

def menu(old, name):
    title, path, args = MENUS[name]
    entry = f'''[[entry]]
id = "{STEP}-{name}"
title = "{title}"
type = "efi"
path = "EL2B/{path}"
dtb = "EL2B/e0a.dtb"
args = "{args}"
enabled = true

'''
    second = old.index("[[entry]]", old.index("[[entry]]") + 1)
    new = old[:second] + entry + old[second:]
    a = tomllib.loads(old); line = f'default = "{a["boot"]["default"]}"'
    assert new.count(line) == 1
    new = new.replace(line, f'default = "{STEP}-{name}"'); b = tomllib.loads(new)
    assert b.pop("boot") == a.pop("boot") | {"default": f"{STEP}-{name}"}
    mine = b["entry"].pop(1)
    assert mine["id"] == f"{STEP}-{name}" and a == b               # nothing else in the menu changed
    assert len(mine["args"]) < 1023, f"boot args too long: {len(mine['args'])}"
    (B / f"args-{name}.txt").write_text(mine["args"])
    return new.encode()

live = pathlib.Path(sys.argv[1]).read_bytes(); old = live.decode()
assert not any(e["id"].startswith(("e0a-", "e1a-", "e1b-", "e2-", "e3-", "e4-", "e4l-", "v1-", "v2-", "v3-", "v3a-", "v3b-", "v3c", "v3d1-", "v3d2-", "v3d3-", "v3d4-", "p1base-", "p1opt-", "p1soak-", "p2-", "p3-", "p4-", "g1-", "g2-", "w1-", "w2-", "g3-", "g3nw-", "g4-", "g5-", "m1-", "el2-")) for e in tomllib.loads(old)["entry"]), "this copy already has a test entry; restore the live menu first"
out = {}
for name, src in FILES.items():
    d = out[name] = src.read_bytes()
    if name.endswith(".efi"):
        nt = struct.unpack_from("<I", d, 0x3C)[0]
        assert d[:2] == b"MZ" and d[nt:nt+4] == b"PE\0\0" and struct.unpack_from("<H", d, nt+4)[0] == 0xAA64, name
        assert struct.unpack_from("<H", d, nt + 24 + 68)[0] == 10, name
    if name in PINNED: assert sha(d) == PINNED[name], name
if STEP in ("e2", "e3"):
    adt = B / "xnu.adt"; subprocess.run([sys.executable, ROOT / "tools/stage1-kernel/build_x1e_adt.py", "--el2", "--output", adt], check=True, stdout=subprocess.DEVNULL)
    out |= {n + ".adt": adt.read_bytes() for n in XNU}
out |= {"live.toml": live, "control.toml": menu(old, "control"), "el2.toml": menu(old, "el2")}
STAGE.mkdir(parents=True, exist_ok=True)
for n in [*XNU, *(x + e for x in XNU for e in (".adt", ".trustcache", ".gpuaddon")), "ramdisk.img"]:   # left from an earlier E2 to E4 stage, made by this script
    if n not in out: (STAGE / n).unlink(missing_ok=True)
extra = {p.name for p in STAGE.iterdir()} - set(out) - {"manifest.txt"}
assert not extra, f"unexpected files in {STAGE}: {extra}"
for name, d in out.items(): (STAGE / name).write_bytes(d)
text = "".join(f"{sha(d)}  {name}\n" for name, d in out.items())
(STAGE / "manifest.txt").write_text(text); print(text, end="")
print("probe build", (B / "build-id").read_text().strip())
