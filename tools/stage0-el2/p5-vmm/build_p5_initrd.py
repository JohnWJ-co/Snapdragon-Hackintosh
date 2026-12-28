#!/usr/bin/env python3
"""Builds build/p5-vmm/initrd-p5.gz from build/el2-v3-work/initrd-d3 (read-only) plus:
  - statically compiled guest_init_p5 (/init)
  - /etc/ssl/certs/ca-certificates.crt (from host)
  - /usr/bin/e2fsck (optional, host arm64 binary + already-present ext2 libs)
Never modifies build/el2-v3-work/initrd-d3.
"""
import gzip
import os
import pathlib
import shutil
import subprocess as sp

ROOT = pathlib.Path(__file__).resolve().parents[3]
SRC_DIR = ROOT / "build/el2-v3-work/initrd-d3"
OUT_DIR = ROOT / "build/p5-vmm"
STAGE = OUT_DIR / "initrd-root"
INIT_SRC = pathlib.Path(__file__).resolve().parent / "guest_init_p5.c"


def main():
    if not SRC_DIR.exists():
        raise SystemExit(f"missing {SRC_DIR}")
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    if STAGE.exists():
        shutil.rmtree(STAGE)
    shutil.copytree(SRC_DIR, STAGE, symlinks=True)

    # Remove unused stage-d3 image.tar / bundle to keep initrd smaller and clean
    (STAGE / "image.tar").unlink(missing_ok=True)
    bundle = STAGE / "bundle"
    if bundle.exists():
        shutil.rmtree(bundle)

    # Compile static arm64 init
    init_bin = STAGE / "init"
    sp.run(["gcc", "-O2", "-static", "-Wall", str(INIT_SRC), "-o", str(init_bin)], check=True)
    init_bin.chmod(0o755)

    # Add CA certificate bundle for HTTPS docker pull
    ca_src = pathlib.Path("/etc/ssl/certs/ca-certificates.crt")
    if ca_src.exists():
        ca_dst = STAGE / "etc/ssl/certs/ca-certificates.crt"
        ca_dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(ca_src.resolve(), ca_dst)

    # Add host arm64 e2fsck (all 6 shared libs are already in initrd-d3)
    e2_src = pathlib.Path("/usr/bin/e2fsck")
    if e2_src.exists():
        shutil.copy2(e2_src, STAGE / "usr/bin/e2fsck")

    # Add iptables-nft + xtables plugins so Docker bridge/NAT works with built-in netfilter kernel
    ipt_src = pathlib.Path("/usr/bin/xtables-nft-multi")
    if ipt_src.exists():
        shutil.copy2(ipt_src, STAGE / "usr/bin/xtables-nft-multi")
        for alias in ("iptables", "iptables-save", "iptables-restore", "ip6tables", "ip6tables-save", "ip6tables-restore"):
            link = STAGE / "usr/bin" / alias
            if link.exists() or link.is_symlink():
                link.unlink()
            link.symlink_to("xtables-nft-multi")
        for libname in ("libxtables.so.12", "libmnl.so.0", "libnftnl.so.11"):
            lp = pathlib.Path("/usr/lib") / libname
            if lp.exists():
                real_lp = lp.resolve()
                shutil.copy2(real_lp, STAGE / "usr/lib" / libname)
                shutil.copy2(real_lp, STAGE / "lib" / libname)
        xt_src = pathlib.Path("/usr/lib/xtables")
        if xt_src.exists():
            xt_dst = STAGE / "usr/lib/xtables"
            if xt_dst.exists():
                shutil.rmtree(xt_dst)
            shutil.copytree(xt_src, xt_dst)

    # Fix /etc/nsswitch.conf so DNS resolution is enabled (initrd-d3 only has 'hosts: files')
    (STAGE / "etc/nsswitch.conf").write_text("hosts: files dns\n")

    # Add NSS libs so glibc DNS resolution works cleanly in guest
    for nsslib in ("libnss_dns.so.2", "libnss_files.so.2"):
        lp = pathlib.Path("/usr/lib") / nsslib
        if lp.exists():
            real_lp = lp.resolve()
            shutil.copy2(real_lp, STAGE / "usr/lib" / nsslib)
            shutil.copy2(real_lp, STAGE / "lib" / nsslib)

    # Remove old 7.3.8 .ko modules (all drivers are built-in in linux-7.3.11-binder)
    mods = STAGE / "lib/modules"
    if mods.exists():
        shutil.rmtree(mods)

    # Pack as cpio newc + gzip (including symlinks cleanly via find -print0)
    out_gz = OUT_DIR / "initrd-p5.gz"
    found = sp.run(["find", ".", "-print0"], cwd=STAGE, stdout=sp.PIPE, check=True)
    cpio = sp.run(
        ["cpio", "-o", "-H", "newc", "-0", "--quiet"],
        cwd=STAGE,
        input=found.stdout,
        stdout=sp.PIPE,
        check=True,
    )
    out_gz.write_bytes(gzip.compress(cpio.stdout, compresslevel=6))
    print(f"wrote {out_gz} ({out_gz.stat().st_size} B)")


if __name__ == "__main__":
    main()
