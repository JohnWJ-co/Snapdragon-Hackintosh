#!/usr/bin/env python3
"""Builds initrd-b.gz (offline runc + containerd + dockerd + image.tar) and optionally initrd-c.gz (+ vsock-proxy)."""
import hashlib, io, json, os, pathlib, shutil, subprocess as sp, sys, tarfile

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parents[1]
WORK = ROOT / "build/el2-v3-work"
MODE = sys.argv[1] if len(sys.argv) > 1 else "b"
assert MODE in ("b", "c", "d2", "d3"), MODE

ROOTFS = WORK / f"initrd-{MODE}"
OUT_GZ = WORK / f"initrd-{MODE}.gz"

BINS = [
    "/usr/bin/runc",
    "/usr/bin/containerd",
    "/usr/bin/containerd-shim-runc-v2",
    "/usr/bin/dockerd",
    "/usr/bin/docker",
]

LIBS = [
    "/usr/lib/ld-linux-aarch64.so.1",
    "/usr/lib/libc.so.6",
    "/usr/lib/libgcc_s.so.1",
    "/usr/lib/libsystemd.so.0",
    "/usr/lib/libpathrs.so",
    "/usr/lib/libseccomp.so.2",
    "/usr/lib/libresolv.so.2",
]

KREL = os.environ.get("KERNEL_RELEASE", os.uname().release)
MODS = [
    f"/usr/lib/modules/{KREL}/kernel/fs/overlayfs/overlay.ko.zst",
    f"/usr/lib/modules/{KREL}/kernel/drivers/net/veth.ko.zst",
    f"/usr/lib/modules/{KREL}/kernel/net/llc/llc.ko.zst",
    f"/usr/lib/modules/{KREL}/kernel/net/802/stp.ko.zst",
    f"/usr/lib/modules/{KREL}/kernel/net/bridge/bridge.ko.zst",
    f"/usr/lib/modules/{KREL}/kernel/net/vmw_vsock/vsock.ko.zst",
    f"/usr/lib/modules/{KREL}/kernel/net/vmw_vsock/vmw_vsock_virtio_transport_common.ko.zst",
    f"/usr/lib/modules/{KREL}/kernel/net/vmw_vsock/vmw_vsock_virtio_transport.ko.zst",
]

def build_docker_image_tar(app_bytes: bytes, out_tar: pathlib.Path, tag: str = "v3test:latest"):
    """Build a minimal Docker v1.2 `docker load`-compatible image archive containing /app."""
    layer_buf = io.BytesIO()
    with tarfile.open(fileobj=layer_buf, mode="w", format=tarfile.USTAR_FORMAT) as lt:
        ti = tarfile.TarInfo("app")
        ti.size = len(app_bytes)
        ti.mode = 0o755
        ti.uid = 0
        ti.gid = 0
        lt.addfile(ti, io.BytesIO(app_bytes))
    layer_bytes = layer_buf.getvalue()
    layer_sha = hashlib.sha256(layer_bytes).hexdigest()
    layer_name = f"{layer_sha}/layer.tar"

    cfg = {
        "architecture": "arm64",
        "os": "linux",
        "config": {
            "Cmd": ["/app"],
            "Env": ["PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"],
            "WorkingDir": "/",
        },
        "rootfs": {
            "type": "layers",
            "diff_ids": [f"sha256:{layer_sha}"],
        },
        "history": [{"created": "2026-12-26T00:00:00Z", "created_by": "v3-build"}],
    }
    cfg_bytes = json.dumps(cfg).encode()
    cfg_sha = hashlib.sha256(cfg_bytes).hexdigest()
    cfg_name = f"{cfg_sha}.json"

    manifest = [{
        "Config": cfg_name,
        "RepoTags": [tag],
        "Layers": [layer_name],
    }]
    manifest_bytes = json.dumps(manifest).encode()

    with tarfile.open(out_tar, mode="w", format=tarfile.USTAR_FORMAT) as tf:
        for name, data in [(cfg_name, cfg_bytes), (layer_name, layer_bytes), ("manifest.json", manifest_bytes)]:
            ti = tarfile.TarInfo(name)
            ti.size = len(data)
            ti.mode = 0o644
            tf.addfile(ti, io.BytesIO(data))

def copy_file(src: str, dst: pathlib.Path, mode=0o755):
    dst.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(src, dst)
    os.chmod(dst, mode)

def main():
    if ROOTFS.exists():
        shutil.rmtree(ROOTFS)
    for d in ["proc", "sys", "dev", "tmp", "run", "root", "etc/containerd",
              "usr/bin", "usr/lib", "lib/modules", "var/lib/docker",
              "var/lib/containerd", "var/run", "mnt/host", "bundle/rootfs"]:
        (ROOTFS / d).mkdir(parents=True, exist_ok=True)
    # Also ensure /lib/ld-linux-aarch64.so.1 resolves via /lib symlinked or copied
    msg = "V3B CONTAINER OK" if MODE == "b" else "V3C CONTAINER OK"
    app_bin = WORK / f"container_app_{MODE}"
    sp.run(["gcc", "-O2", "-static", f'-DCONTAINER_MSG="{msg}"', "-o", app_bin, HERE / "userspace/container_app.c"], check=True)
    sp.run(["strip", app_bin], check=True)

    init_src = HERE / (f"userspace/guest_init_{MODE}.c")
    init_bin = ROOTFS / "init"
    sp.run(["gcc", "-O2", "-static", "-Wall", "-Wextra", "-o", init_bin, init_src], check=True)
    sp.run(["strip", init_bin], check=True)

    # Copy binaries and libraries
    bins = list(BINS) + (["/usr/bin/docker-proxy"] if MODE in ("d2", "d3") else []) + (["/usr/bin/mke2fs"] if MODE == "d3" else [])
    for b in bins:
        copy_file(b, ROOTFS / b.lstrip("/"), 0o755)
    # Copy libraries once to /usr/lib and symlink from /lib (keeps /lib/modules real dir)
    libs = list(LIBS) + ([
        "/usr/lib/libext2fs.so.2",
        "/usr/lib/libcom_err.so.2",
        "/usr/lib/libblkid.so.1",
        "/usr/lib/libuuid.so.1",
        "/usr/lib/libe2p.so.2",
    ] if MODE == "d3" else [])
    for lib in libs:
        name = pathlib.Path(lib).name
        copy_file(lib, ROOTFS / "usr/lib" / name, 0o755)
        (ROOTFS / "lib" / name).symlink_to(f"/usr/lib/{name}")

    # Decompress kernel modules
    mods = list(MODS) + ([f"/usr/lib/modules/{KREL}/kernel/fs/fuse/virtiofs.ko.zst"] if MODE == "d3" else [])
    for m in mods:
        name = pathlib.Path(m).name.removesuffix(".zst")
        out_ko = ROOTFS / "lib/modules" / name
        sp.run(["zstd", "-d", "-f", "-q", "-o", out_ko, m], check=True)

    # Minimal /etc files
    (ROOTFS / "etc/passwd").write_text("root:x:0:0:root:/root:/bin/sh\n")
    (ROOTFS / "etc/group").write_text("root:x:0:\n")
    (ROOTFS / "etc/hosts").write_text("127.0.0.1 localhost\n")
    (ROOTFS / "etc/nsswitch.conf").write_text("hosts: files\n")
    (ROOTFS / "etc/os-release").write_text('NAME="V3 Linux"\nID=v3linux\nVERSION_ID="1.0"\n')
    (ROOTFS / "etc/containerd/config.toml").write_text(
        'version = 2\n'
        'root = "/var/lib/containerd"\n'
        'state = "/run/containerd"\n'
        '[grpc]\n'
        '  address = "/run/containerd/containerd.sock"\n'
        '[plugins."io.containerd.grpc.v1.cri"]\n'
        '  disable_snapshot_annotations = false\n'
    )

    # OCI bundle for direct runc test
    copy_file(str(app_bin), ROOTFS / "bundle/rootfs/app", 0o755)
    oci_cfg = {
        "ociVersion": "1.0.2",
        "process": {
            "terminal": False,
            "user": {"uid": 0, "gid": 0},
            "args": ["/app"],
            "env": ["PATH=/usr/bin:/bin"],
            "cwd": "/",
        },
        "root": {"path": "rootfs", "readonly": True},
        "hostname": "v3runc",
        "mounts": [
            {"destination": "/proc", "type": "proc", "source": "proc"},
            {"destination": "/dev", "type": "tmpfs", "source": "tmpfs", "options": ["nosuid", "strictatime", "mode=755", "size=65536k"]},
        ],
        "linux": {
            "namespaces": [
                {"type": "pid"},
                {"type": "ipc"},
                {"type": "uts"},
                {"type": "mount"},
            ]
        },
    }
    (ROOTFS / "bundle/config.json").write_text(json.dumps(oci_cfg, indent=2))

    # Offline Docker image.tar
    build_docker_image_tar(app_bin.read_bytes(), ROOTFS / "image.tar", "v3test:latest")

    # Pack cpio.gz
    cpio_proc = sp.Popen(
        f"cd '{ROOTFS}' && find . -print0 | cpio --null -o --format=newc --quiet | gzip -6 > '{OUT_GZ}'",
        shell=True, executable="/bin/bash"
    )
    assert cpio_proc.wait() == 0, "cpio/gzip failed"
    sz = OUT_GZ.stat().st_size
    print(f"Built {OUT_GZ}: {sz / (1024*1024):.2f} MiB ({sz} bytes)")

if __name__ == "__main__":
    main()
