#!/usr/bin/env python3
"""Builds E4's user space: launchd (arm64), the test program (arm64e), optional V3 VMM + Linux guest, the RAM disk, and the trust cache. Local only.
usage: build_e4_ramdisk.py [--v3a | --v3b | --v3c]
  (default) E4 N4KROOT v1: launchd + probe.bin
  --v3a     N4KROOT v2: + vmm + Image.gz + initrd-a.gz
  --v3b     N4KROOT v2: + vmm + Image.gz + initrd-b.gz
  --v3c     N4KROOT v2: + vmm (vsock) + docker CLI + Image.gz + initrd-c.gz
X1E_PID1=dmtest or k2test puts that program in the place of launchd: tests of /dev/x1evm for QEMU (dm-press=N in the boot arguments: under memory pressure).
Result: build/el2-e4/ramdisk.img (or ramdisk-v3*.img) and trustcache."""
import importlib.util, os, pathlib, shutil, struct, subprocess as sp, sys
HERE = pathlib.Path(__file__).resolve().parent; ROOT = HERE.parents[1]; OUT = ROOT / "build/el2-e4"; V3 = ROOT / "build/el2-v3-work"; sys.dont_write_bytecode = True
s = importlib.util.spec_from_file_location("stage1", ROOT / "tools/stage1-kc/build_userspace_and_ramdisk.py"); stage1 = importlib.util.module_from_spec(s); s.loader.exec_module(stage1)

def program(name, arch, extra_cflags=(), extra_srcs=()):
    src, obj, out = HERE / f"userspace/{name}.c", OUT / f"{name}.o", OUT / name
    objs = [obj]
    cflags = [stage1.CLANG, "-target", f"{arch}-apple-macos15.0", "-DX1E_FREESTANDING", "-ffreestanding", "-fno-builtin", "-fno-stack-protector", "-fno-PIC", "-O2", "-Wall", "-Wextra", "-Werror",
              "-Wno-misleading-indentation", "-Wno-unused-function", "-Wno-unused-value", "-Wno-unused-parameter", *extra_cflags,
              *(["-fptrauth-calls", "-fptrauth-returns", "-fptrauth-intrinsics", "-fptrauth-auth-traps"] if arch == "arm64e" else [])]
    sp.run([*cflags, "-c", src, "-o", obj], check=True)
    for es in extra_srcs:
        ep = HERE / f"userspace/{es}.c"; eo = OUT / f"{es}.o"
        sp.run([*cflags, "-c", ep, "-o", eo], check=True)
        objs.append(eo)
    sp.run([stage1.DARWIN_LD, "-arch", arch, "-static", "-e", "_start", "-segalign", "0x4000", "-o", out, *objs], check=True)
    return out, stage1.adhoc_sign_macho_4k(out, f"com.x1e.{name}")

def build_n4kroot_v2(entries, out_path):
    """entries: list of (name, pathlib.Path). First entry must be launchd, second probe.bin."""
    assert 2 <= len(entries) <= 16
    hdr = bytearray(4096)
    struct.pack_into("<8sII", hdr, 0, b"N4KROOT\x00", 2, len(entries))
    offset = 4096
    chunks = []
    for i, (name, path) in enumerate(entries):
        data = path.read_bytes()
        nb = name.encode("ascii")
        assert len(nb) < 32
        struct.pack_into("<32sQQ", hdr, 16 + i * 48, nb.ljust(32, b"\0"), offset, len(data))
        pad = (-len(data)) % 4096
        chunks.append(data + b"\0" * pad)
        offset += len(data) + pad
    img = bytes(hdr) + b"".join(chunks)
    assert len(img) <= 256 * 1024 * 1024, f"ramdisk too big: {len(img)}"
    out_path.write_bytes(img)
    print(f"Built N4KROOT v2 RAMDisk: {out_path} ({len(img) / (1024*1024):.2f} MiB, {len(entries)} entries)")

OUT.mkdir(parents=True, exist_ok=True)
mode = sys.argv[1] if len(sys.argv) > 1 else ""
PID1 = os.environ.get("X1E_PID1", "e4_launchd")
launchd, h1 = program(PID1, "arm64")
probe, h2 = program("e4_probe", "arm64e")
hashes = [h1, h2]
stage1.MAC_TRUSTCACHE = OUT / "no-apple-list"

if mode in ("--v3a", "--v3b", "--v3c", "--v3d1", "--v3d2", "--v3d3", "--v3d4", "--p1soak", "--p2"):
    with_vsock = mode in ("--v3c", "--v3d1", "--v3d2", "--v3d3", "--v3d4", "--p1soak", "--p2")
    with_d3 = mode in ("--v3d3", "--v3d4", "--p1soak", "--p2")
    vflags = ["-DVMM_WITH_VSOCK=1", "-DGUEST_RAM_SIZE=0x20000000ULL"] if with_vsock else (["-DGUEST_RAM_SIZE=0x20000000ULL"] if mode == "--v3b" or PID1 != "e4_launchd" else [])
    vsrcs = ["virtio_vsock"] if with_vsock else []
    if with_d3:
        vflags.append("-DVMM_WITH_D3=1")
        vsrcs += ["virtio_blk", "virtio_fs"]
    vmm, h3 = program("vmm", "arm64", vflags, vsrcs)
    hashes.append(h3)
    initrd = V3 / {"--v3a": "initrd-a.gz", "--v3b": "initrd-b.gz", "--v3c": "initrd-c.gz", "--v3d1": "initrd-c.gz", "--v3d2": "initrd-d2.gz", "--v3d3": "initrd-d3.gz", "--v3d4": "initrd-d3.gz", "--p1soak": "initrd-d3.gz", "--p2": "initrd-d3.gz"}[mode]
    entries = [("launchd", launchd), ("probe.bin", probe), ("vmm", vmm), ("guest-Image.gz", V3 / "Image.gz"), ("guest-initrd.gz", initrd)]
    if with_vsock:
        dcli, h4 = program("docker_cli", "arm64")
        hashes.append(h4)
        entries.append(("docker", dcli))
    if mode == "--p2":
        p2c, h5 = program("p2_disk_check", "arm64")
        hashes.append(h5)
        entries.append(("p2_disk_check", p2c))
    out_img = OUT / f"ramdisk-{mode[2:]}.img"
    build_n4kroot_v2(entries, out_img)
    tc_out = OUT / f"trustcache-{mode[2:]}"
    stage1.build_trustcache_bundle(hashes, tc_out)
else:
    stage1.build_trustcache_bundle(hashes, OUT / "trustcache")
    stage1.build_n4kroot_ramdisk(launchd, probe, OUT / "ramdisk.img")
    for k in OUT.glob("kc-*.macho"):
        shutil.copyfile(OUT / "trustcache", f"{k}.trustcache")
