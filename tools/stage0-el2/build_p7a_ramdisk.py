#!/usr/bin/env python3
"""Builds standalone P7-A test RAM disk (build/el2-p7a/ramdisk-p7a.img) containing:
  - launchd (reused minimal launcher that runs /hvref_x1e when x1e-hvref=1)
  - probe.bin
  - hvref_x1e (linked against clean-room libx1ehv: x1e_hv.c + x1e_hv_gic.c)
Does NOT touch build/el2-e4/ramdisk*.img.
"""
import importlib.util
import pathlib
import struct
import subprocess as sp
import sys

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parents[1]
OUT = ROOT / "build/el2-p7a"
E4 = ROOT / "build/el2-e4"
sys.dont_write_bytecode = True

s = importlib.util.spec_from_file_location("stage1", ROOT / "tools/stage1-kc/build_userspace_and_ramdisk.py")
stage1 = importlib.util.module_from_spec(s)
s.loader.exec_module(stage1)

HVLIB = HERE / "hvlib"


def build_hvref():
    OUT.mkdir(parents=True, exist_ok=True)
    cflags = [
        stage1.CLANG, "-target", "arm64-apple-macos15.0",
        "-DX1E_FREESTANDING", "-ffreestanding", "-fno-builtin",
        "-fno-stack-protector", "-fno-PIC", "-O2",
        "-Wall", "-Wextra", "-Werror",
        "-Wno-misleading-indentation", "-Wno-unused-function",
        "-Wno-unused-value", "-Wno-unused-parameter",
        "-I", str(HVLIB / "include"),
        "-I", str(HERE / "userspace"),
    ]
    srcs = [
        HVLIB / "hvref_x1e.c",
        HVLIB / "x1e_hv.c",
        HVLIB / "x1e_hv_gic.c",
    ]
    objs = []
    for src in srcs:
        obj = OUT / (src.stem + ".o")
        sp.run([*cflags, "-c", str(src), "-o", str(obj)], check=True)
        objs.append(obj)
    out = OUT / "hvref_x1e"
    sp.run([stage1.DARWIN_LD, "-arch", "arm64", "-static", "-e", "_start", "-segalign", "0x4000", "-o", str(out), *map(str, objs)], check=True)
    cdhash = stage1.adhoc_sign_macho_4k(out, "com.x1e.hvref_x1e")
    print(f"built {out} ({out.stat().st_size} B, cdhash={cdhash.hex()[:16]}...)")
    return out, cdhash


def build_linux_boot():
    OUT.mkdir(parents=True, exist_ok=True)
    cflags = [
        stage1.CLANG, "-target", "arm64-apple-macos15.0",
        "-DX1E_FREESTANDING", "-ffreestanding", "-fno-builtin",
        "-fno-stack-protector", "-fno-PIC", "-O2",
        "-Wall", "-Wextra", "-Werror",
        "-Wno-misleading-indentation", "-Wno-unused-function",
        "-Wno-unused-value", "-Wno-unused-parameter",
        "-I", str(HVLIB / "include"),
        "-I", str(HERE / "userspace"),
    ]
    srcs = [
        HVLIB / "hv_linux_boot.c",
        HVLIB / "x1e_hv.c",
        HVLIB / "x1e_hv_gic.c",
    ]
    objs = []
    for src in srcs:
        obj = OUT / (src.stem + ".linux.o")
        sp.run([*cflags, "-c", str(src), "-o", str(obj)], check=True)
        objs.append(obj)
    out = OUT / "hv_linux_boot"
    sp.run([stage1.DARWIN_LD, "-arch", "arm64", "-static", "-e", "_start", "-segalign", "0x4000", "-o", str(out), *map(str, objs)], check=True)
    cdhash = stage1.adhoc_sign_macho_4k(out, "com.x1e.hv_linux_boot")
    print(f"built {out} ({out.stat().st_size} B, cdhash={cdhash.hex()[:16]}...)")
    return out, cdhash


def build_mini_launchd(with_linux=False):
    """Minimal launchd that runs /hvref_x1e (default) or /hv_linux_boot 1 & 4 (--linux)."""
    src = OUT / ("p7a_launchd_linux.c" if with_linux else "p7a_launchd.c")
    body = r'''
#include "e4_common.h"
#ifndef SYS_reboot
#define SYS_reboot 55
#endif
#ifndef SYS_dup2
#define SYS_dup2 90
#endif

static int run_and_wait(const char *path, const char *arg1) {
    char *argv[] = { (char *)path, (char *)arg1, 0 };
    char *envp[] = { 0 };
    int pid = sys_fork();
    if (pid == 0) {
        int rc = sys_execve(path, argv, envp);
        fd_puts(1, "[p7a] execve failed\n");
        int err = 0;
        (void)darwin_syscall6(SYS_exit, (uint64_t)(rc < 0 ? 127 : 1), 0, 0, 0, 0, 0, &err);
        for (;;) {}
    }
    int status = 0;
    while (sys_wait4(pid, &status, 0) < 0) {}
    int code = (status >> 8) & 0xff;
    int sig = status & 0x7f;
    fd_puts(1, "[p7a] ");
    fd_puts(1, path);
    if (arg1) { fd_puts(1, " "); fd_puts(1, arg1); }
    fd_puts(1, " exit code=");
    fd_put_u64(1, (uint64_t)code);
    fd_puts(1, " sig=");
    fd_put_u64(1, (uint64_t)sig);
    fd_puts(1, "\n");
    return (code == 0 && sig == 0) ? 0 : -1;
}

void start(void) {
    int cfd = sys_open("/dev/console", 2 /* O_RDWR */, 0);
    if (cfd >= 0) {
        int err = 0;
        (void)darwin_syscall6(SYS_dup2, (uint64_t)cfd, 0, 0, 0, 0, 0, &err);
        (void)darwin_syscall6(SYS_dup2, (uint64_t)cfd, 1, 0, 0, 0, 0, &err);
        (void)darwin_syscall6(SYS_dup2, (uint64_t)cfd, 2, 0, 0, 0, 0, &err);
        if (cfd > 2) (void)sys_close(cfd);
    }
    fd_puts(1, "[p7a] launchd start\n");
'''
    if with_linux:
        body += r'''
    int r1 = run_and_wait("/hv_linux_boot", "1");
    int r4 = run_and_wait("/hv_linux_boot", "4");
    if (r1 == 0 && r4 == 0) fd_puts(1, "P7A HVLIB LINUX RESULT: PASS\n");
    else fd_puts(1, "P7A HVLIB LINUX RESULT: FAIL\n");
'''
    else:
        body += r'''
    if (run_and_wait("/hvref_x1e", 0) == 0) fd_puts(1, "P7A HVLIB RESULT: PASS\n");
    else fd_puts(1, "P7A HVLIB RESULT: FAIL\n");
'''
    body += r'''
    fd_puts(1, "[p7a] restarting\n");
    int err = 0;
    (void)darwin_syscall6(SYS_reboot, 0x404, 0, 0, 0, 0, 0, &err);
    for (;;) {}
}
'''
    src.write_text(body)
    cflags = [
        stage1.CLANG, "-target", "arm64-apple-macos15.0",
        "-DX1E_FREESTANDING", "-ffreestanding", "-fno-builtin",
        "-fno-stack-protector", "-fno-PIC", "-O2",
        "-I", str(HERE / "userspace"),
    ]
    obj = OUT / (src.stem + ".o")
    out = OUT / src.stem
    sp.run([*cflags, "-c", str(src), "-o", str(obj)], check=True)
    sp.run([stage1.DARWIN_LD, "-arch", "arm64", "-static", "-e", "_start", "-segalign", "0x4000", "-o", str(out), str(obj)], check=True)
    cdhash = stage1.adhoc_sign_macho_4k(out, "com.x1e.p7a_launchd")
    return out, cdhash


def build_n4kroot_v2(entries, out_path):
    hdr = bytearray(4096)
    struct.pack_into("<8sII", hdr, 0, b"N4KROOT\x00", 2, len(entries))
    offset = 4096
    chunks = []
    for i, (name, path) in enumerate(entries):
        data = path.read_bytes()
        nb = name.encode("ascii")
        struct.pack_into("<32sQQ", hdr, 16 + i * 48, nb.ljust(32, b"\0"), offset, len(data))
        chunks.append(data)
        pad = (-len(data)) % 4096
        if pad:
            chunks.append(bytes(pad))
        offset += len(data) + pad
    out_path.write_bytes(bytes(hdr) + b"".join(chunks))
    print(f"wrote {out_path} ({out_path.stat().st_size} B)")


def main():
    with_linux = "--linux" in sys.argv[1:]
    stage1.MAC_TRUSTCACHE = OUT / "no-apple-list"
    if with_linux:
        lboot, lb_cd = build_linux_boot()
        launchd, ld_cd = build_mini_launchd(with_linux=True)
        v3_img = ROOT / "build/el2-v3-work/Image.gz"
        v3_ird = ROOT / "build/el2-v3-work/initrd-a.gz"
        if not v3_img.exists() or not v3_ird.exists():
            raise SystemExit("missing build/el2-v3-work/Image.gz or initrd-a.gz")
        entries = [
            ("launchd", launchd),
            ("hv_linux_boot", lboot),
            ("guest-Image.gz", v3_img),
            ("guest-initrd.gz", v3_ird),
        ]
        build_n4kroot_v2(entries, OUT / "ramdisk-p7a-linux.img")
        stage1.build_trustcache_bundle([ld_cd, lb_cd], OUT / "trustcache-p7a-linux")
        print(f"wrote {OUT / 'trustcache-p7a-linux'} ({(OUT / 'trustcache-p7a-linux').stat().st_size} B)")
        return

    hvref, hv_cd = build_hvref()
    launchd, ld_cd = build_mini_launchd(with_linux=False)
    probe = E4 / "probe.bin"
    entries = [("launchd", launchd), ("hvref_x1e", hvref)]
    if probe.exists():
        entries.insert(1, ("probe.bin", probe))
    build_n4kroot_v2(entries, OUT / "ramdisk-p7a.img")
    stage1.build_trustcache_bundle([ld_cd, hv_cd], OUT / "trustcache-p7a")
    print(f"wrote {OUT / 'trustcache-p7a'} ({(OUT / 'trustcache-p7a').stat().st_size} B)")


if __name__ == "__main__":
    main()
