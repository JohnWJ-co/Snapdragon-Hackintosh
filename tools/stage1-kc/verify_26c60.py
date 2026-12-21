"""离线核对 26C60 桌面 KC 中实际加载的内核、驱动和配套文件。"""
import argparse
import os
import plistlib
import struct
import sys
import uuid
from pathlib import Path

from verify_stage1_kc import fail, parse_adt_node, verify_kc, verify_trustcache

DVM = Path(os.environ.get("DVM_DIR", Path.home() / "Documents/Github/xnulinux-dvm"))
sys.path.insert(0, str(DVM / "scripts"))
from fileset_kc import Kernelcache


def member_uuid(kc, name):
    start = kc.entries[name]["fileoff"]
    at = start + 32
    for _ in range(struct.unpack_from("<I", kc.data, start + 16)[0]):
        cmd, size = struct.unpack_from("<II", kc.data, at)
        if cmd == 0x1B:
            return str(uuid.UUID(bytes=kc.data[at+8:at+24]))
        at += size
    fail(f"{name} lacks LC_UUID")


def verify_apple_members(kc, source):
    names = {name for name in kc.entries if name.startswith("com.apple.") and name != "com.apple.kernel"}
    if not names:
        fail("No Apple kexts in KC")
    for name in sorted(names):
        if name not in source.entries or member_uuid(kc, name) != member_uuid(source, name):
            fail(f"{name}: UUID mismatch with Apple KC")
    print(f"[OK] {len(names)} Apple kext UUIDs match source KC")


def verify_loaded(kc, versions, path):
    # kmutil 把 KPI 显示为独立行，UUID 取内核成员。其他成员按需加载。
    seen = set()
    for line in path.read_text().splitlines():
        fields = line.split()
        if not fields or not fields[0].isdigit():
            continue
        if len(fields) < 8:
            fail(f"Truncated kmutil row: {line}")
        name, version, loaded_uuid = fields[5:8]
        if name in seen:
            fail(f"Duplicate kmutil row: {name}")
        seen.add(name)
        member = name
        if name.startswith("com.apple.kpi."):
            member = "com.apple.kernel"
            if name not in versions or version != f"({versions[name]})":
                fail(f"{name}: loaded version {version} differs from prelink info")
        if member not in kc.entries or loaded_uuid.lower() != member_uuid(kc, member):
            fail(f"{name}: loaded UUID {loaded_uuid} differs from KC")
    required = {"com.apple.kpi.bsd", "com.apple.kpi.mach", "com.apple.kpi.iokit",
                "com.apple.filesystems.apfs", "com.apple.iokit.IOSurface", "com.x1e.driver.GopDisplay"}
    if required - seen:
        fail(f"Missing loaded members: {sorted(required - seen)}")
    kpis = sum(name.startswith("com.apple.kpi.") for name in seen)
    apple = sum(name.startswith("com.apple.") for name in seen) - kpis
    print(f"[OK] {len(seen)} loaded UUIDs match KC: {kpis} KPIs, {apple} Apple kexts, {len(seen)-kpis-apple} other kexts")


def verify_kernel(kc, control):
    kernel = kc.macho("com.apple.kernel")
    symbols = {n: v for n, _, section, _, v in kc.symbols(kernel) if section and v}

    def read_string(name):
        start = kc.file_offset(symbols[name])
        return kc.data[start:start + 256].split(b"\0", 1)[0].decode()

    banner = read_string("_version")
    release = read_string("_osrelease")
    version = tuple(struct.unpack_from("<I", kc.data, kc.file_offset(symbols[name]))[0]
                    for name in ("_version_major", "_version_minor", "_version_revision"))
    if release != "27.3.0" or version != (27, 3, 0) or not banner.startswith("Darwin Kernel Version 27.3.0:"):
        fail(f"Darwin release mismatch: {release}, {version}, {banner}")
    if "xnu-12377.121.6-X1E-compat-26C60/" not in banner:
        fail("Missing X1E source version in kernel banner")
    print(f"[OK] osrelease={release}, version={version}, {banner}")
    print(f"[OK] kern.uuid={member_uuid(kc, 'com.apple.kernel')}")

    section = next(s for s in kc.segments if s["name"] == "__PRELINK_INFO")["sections"][0]
    start = section["fileoff"]
    info = plistlib.loads(kc.data[start:start + section["size"]].split(b"\0", 1)[0])
    versions = {entry["CFBundleIdentifier"]: entry.get("CFBundleVersion")
                for entry in info["_PrelinkInfoDictionary"]}
    expected = "27.2.0" if control else "27.3.0"
    for name in ("com.apple.kpi.bsd", "com.apple.kpi.iokit", "com.apple.kpi.mach"):
        if versions.get(name) != expected:
            fail(f"{name}: expected {expected}, got {versions.get(name)}")
    print(f"[OK] KPI={expected}, APFS={versions['com.apple.filesystems.apfs']}, IOSurface={versions['com.apple.iokit.IOSurface']}")

    # DVM 布局预检只覆盖其通用保留清单。逐一复查最终 X1E 成员，排除共享的 LINKEDIT。
    spans = sorted((s["va"], s["va"] + s["size"], name, s["name"])
                   for name in kc.entries for s in kc.macho(name)["segments"]
                   if s["size"] and s["name"] != "__LINKEDIT")
    for left, right in zip(spans, spans[1:]):
        if left[1] > right[0]:
            fail(f"Member segments overlap: {left}, {right}")
    print(f"[OK] {len(spans)} non-overlapping member segments")
    return versions


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("kernel", type=Path)
    parser.add_argument("--control", action="store_true", help="27.2 vma2 驱动对照组")
    parser.add_argument("--usb4-u1", action="store_true", help="确认 USB4 U1 在 fileset 和预链接字典中")
    parser.add_argument("--apple-kc", type=Path, help="核对解压后的 vma2 原始 KC 成员 UUID")
    parser.add_argument("--loaded", type=Path, help="核对靶机 kmutil showloaded --list-only 的输出")
    args = parser.parse_args()
    data = args.kernel.read_bytes()
    verify_kc(data)
    kc = Kernelcache(data)
    versions = verify_kernel(kc, args.control)
    if args.usb4_u1:
        name = "com.x1e.driver.Usb4"
        if args.control or name not in kc.entries or name not in versions:
            fail("Expected USB4 U1 in 26C60 KC and prelink info")
        print(f"[OK] {name} present, version={versions[name]}")
    if args.apple_kc:
        verify_apple_members(kc, Kernelcache(args.apple_kc.read_bytes()))
    if args.loaded:
        verify_loaded(kc, versions, args.loaded)
    root, _ = parse_adt_node(Path(f"{args.kernel}.adt").read_bytes())
    memory = root["children"]["chosen"]["children"]["memory-map"]["props"]
    if root["props"]["model"].rstrip(b"\0") != b"Mac17,11" or "RAMDisk" in memory:
        fail("Expected Mac17,11 desktop ADT")
    if any(memory.get(key) != bytes(16) for key in ("TrustCache", "GpuAddon")):
        fail("Missing desktop memory map placeholders")
    if not Path(f"{args.kernel}.gpuaddon").stat().st_size:
        fail("Empty GPU addon")
    verify_trustcache(Path(f"{args.kernel}.trustcache").read_bytes())


if __name__ == "__main__":
    main()
