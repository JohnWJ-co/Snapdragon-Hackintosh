#!/usr/bin/env python3
"""Offline end-to-end validator for Stage 1.3 artifacts before target deployment.

Strictly simulates:
1. DarwinBoot.efi ParseKernel() for arm64e MH_FILESET (magic, cputype, cpusubtype, <= 256 MiB window,
   LC_SEGMENT_64 bounds, LC_FILESET_ENTRY 'com.apple.kernel' presence & LC_UNIXTHREAD entry point).
2. DarwinBoot.efi ADT checks (/chosen/boot-manifest-hash == 48B, /chosen/memory-map/TrustCache == 16B,
   /chosen/memory-map/RAMDisk == 16B).
3. DarwinBoot.efi ValidTrustCaches() & XNU load_static_trust_cache() (offsets, v2 header, strictly
   sorted unique 20B CDHashes, and presence of our EL0 binaries' CDHashes).
4. XNU mockfs_mountroot() N4KROOT container checks & load_machfile()/load_code_signature() 4K page
   SHA-256 verification for both /sbin/launchd and /probe.bin.
"""
import argparse
import hashlib
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
EFI_DIR = ROOT / "build/efi"

KC_PATH = EFI_DIR / "kc-x1e.macho"
ADT_PATH = EFI_DIR / "kc-x1e.macho.adt"
TC_PATH = EFI_DIR / "kc-x1e.macho.trustcache"
RD_PATH = EFI_DIR / "ramdisk-x1e.img"

KERNEL_LIMIT = (256 - 2) * 1024 * 1024  # DarwinBoot: WINDOW_SIZE - SIZE_2MB
PAGE_4K = 4096


def fail(msg: str):
    print(f"[FAIL] {msg}", file=sys.stderr)
    sys.exit(1)


def find_member_segment_overlaps(data: bytes) -> tuple[list[tuple], int]:
    """Return (overlaps, segment_count) across all MH_FILESET members, excluding shared __LINKEDIT."""
    if len(data) < 32:
        raise ValueError("KC file too small")
    magic, _, _, filetype, ncmds, _, _, _ = struct.unpack_from("<8I", data, 0)
    if magic != 0xFEEDFACF or filetype != 12:
        raise ValueError(f"Expected arm64 MH_FILESET (magic={magic:#x}, filetype={filetype})")

    entries = []
    off = 32
    for _ in range(ncmds):
        if off + 8 > len(data):
            raise ValueError(f"Truncated load command at {off:#x}")
        cmd, cmdsize = struct.unpack_from("<II", data, off)
        if cmdsize < 8 or off + cmdsize > len(data):
            raise ValueError(f"Invalid load command size {cmdsize} at {off:#x}")
        if cmd == 0x80000035:  # LC_FILESET_ENTRY
            _, fileoff, str_off, _ = struct.unpack_from("<QQII", data, off + 8)
            entry_id = data[off + str_off : off + cmdsize].split(b"\0", 1)[0].decode("ascii", errors="replace")
            entries.append((entry_id, fileoff))
        off += cmdsize

    spans = []
    for entry_id, foff in entries:
        if foff + 32 > len(data):
            raise ValueError(f"Member {entry_id} header at {foff:#x} exceeds file length")
        mmagic, _, _, _, mncmds, _, _, _ = struct.unpack_from("<8I", data, foff)
        if mmagic != 0xFEEDFACF:
            raise ValueError(f"Member {entry_id} bad Mach-O magic {mmagic:#x}")
        moff = foff + 32
        for _ in range(mncmds):
            if moff + 8 > len(data):
                raise ValueError(f"Member {entry_id} truncated load command at {moff:#x}")
            c, csz = struct.unpack_from("<II", data, moff)
            if csz < 8 or moff + csz > len(data):
                raise ValueError(f"Member {entry_id} invalid load command size {csz} at {moff:#x}")
            if c == 0x19:  # LC_SEGMENT_64
                segname = data[moff + 8 : moff + 24].split(b"\0", 1)[0].decode("ascii", errors="replace")
                vmaddr, vmsize, _, _ = struct.unpack_from("<4Q", data, moff + 24)
                if vmsize > 0 and segname != "__LINKEDIT":
                    va_end = vmaddr + vmsize
                    if va_end <= vmaddr:
                        raise ValueError(f"Member {entry_id} {segname} VA wraparound: {vmaddr:#x}+{vmsize:#x}")
                    spans.append((vmaddr, va_end, entry_id, segname))
            moff += csz

    spans.sort()
    overlaps = []
    active = None
    for span in spans:
        if active is not None and active[1] > span[0]:
            overlaps.append((active, span))
        if active is None or span[1] > active[1]:
            active = span
    return overlaps, len(spans)


def format_member_overlaps(overlaps: list[tuple], limit: int = 8) -> str:
    parts = [
        f"{l_id} {l_seg} [{l_s:#x}, {l_e:#x}) overlaps {r_id} {r_seg} [{r_s:#x}, {r_e:#x})"
        for (l_s, l_e, l_id, l_seg), (r_s, r_e, r_id, r_seg) in overlaps[:limit]
    ]
    if len(overlaps) > limit:
        parts.append(f"... (+{len(overlaps) - limit} more)")
    return "; ".join(parts)


def verify_member_segments_non_overlapping(data: bytes) -> int:
    try:
        overlaps, count = find_member_segment_overlaps(data)
    except ValueError as err:
        fail(str(err))
    if overlaps:
        fail(f"KC member segments overlap: {format_member_overlaps(overlaps)}")
    return count


def verify_kc(data: bytes):
    if len(data) < 32:
        fail("KC file too small")
    magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags, _ = struct.unpack_from("<8I", data, 0)
    if magic != 0xFEEDFACF or cputype != 0x0100000C:
        fail(f"KC bad magic/cputype: {magic:#x} / {cputype:#x}")
    if (cpusubtype & 0x00FFFFFF) not in (0, 2):
        fail(f"KC unsupported cpusubtype for DarwinBoot: {cpusubtype:#x}")
    if filetype != 12:
        fail(f"KC expected MH_FILESET (12), got {filetype}")

    segments = []
    fileset_entries = {}
    off = 32
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<II", data, off)
        if cmd == 0x19:  # LC_SEGMENT_64
            name = data[off + 8 : off + 24].split(b"\0", 1)[0].decode()
            vmaddr, vmsize, fileoff, filesize = struct.unpack_from("<4Q", data, off + 24)
            if fileoff + filesize > len(data) or filesize > vmsize:
                fail(f"KC segment {name} out of file/vm bounds")
            prot, = struct.unpack_from("<I", data, off + 60)
            if vmsize > 0:
                segments.append((vmaddr, vmaddr + vmsize, fileoff, filesize, name, prot))
        elif cmd == 0x80000035:  # LC_FILESET_ENTRY
            vmaddr, fileoff, str_off, _ = struct.unpack_from("<QQII", data, off + 8)
            entry_id = data[off + str_off : off + cmdsize].split(b"\0", 1)[0].decode()
            fileset_entries[entry_id] = (vmaddr, fileoff)
        off += cmdsize

    if not segments:
        fail("KC has no loadable segments")
    min_va = min(s[0] for s in segments)
    max_va = max(s[1] for s in segments)
    span = max_va - min_va
    if span > KERNEL_LIMIT:
        fail(f"KC VA span {span / (1024*1024):.2f} MiB exceeds DarwinBoot 256 MiB limit")

    if "com.apple.kernel" not in fileset_entries:
        fail("KC missing com.apple.kernel LC_FILESET_ENTRY")
    if "com.x1e.driver.SoftwareAES" not in fileset_entries:
        fail("KC missing com.x1e.driver.SoftwareAES LC_FILESET_ENTRY")

    for req_kext in (
        "com.apple.kec.corecrypto",
        "com.apple.kec.pthread",
        "com.apple.security.AppleImage4",
        "com.apple.driver.AppleMobileFileIntegrity",
        "com.apple.filesystems.apfs",
        "com.apple.filesystems.hfs.kext",
    ):
        if req_kext not in fileset_entries:
            fail(f"KC missing required kext {req_kext}")

    # DarwinBoot ParseKernel(): every fileset header must be loaded at its advertised VA.
    for eid, (va, foff) in fileset_entries.items():
        if not any(s[2] <= foff and foff - s[2] + 32 <= s[3] and va == s[0] + foff - s[2] for s in segments):
            fail(f"KC fileset entry {eid} header not covered by a top-level segment")

    k_va, k_foff = fileset_entries["com.apple.kernel"]
    kmagic, _, ksub, ktype, kncmds, _, kflags = struct.unpack_from("<7I", data, k_foff)
    if kmagic != 0xFEEDFACF or ktype != 2:
        fail("Embedded com.apple.kernel is not MH_EXECUTE")
    if ksub != cpusubtype:
        fail(f"KC cpusubtype {cpusubtype:#x} != kernel member {ksub:#x} (DarwinBoot EFI_LOAD_ERROR; run kc_fix_subtype.py)")
    if not kflags & 0x80000000:
        fail("Kernel member lacks MH_DYLIB_IN_CACHE")

    entry_pc = None
    koff = k_foff + 32
    for _ in range(kncmds):
        c, csz = struct.unpack_from("<II", data, koff)
        if c == 0x19:  # member segment must lie inside a top-level segment (same file mapping, no extra prot)
            mva, msz, mfo, mfs = struct.unpack_from("<4Q", data, koff + 24)
            mprot, = struct.unpack_from("<I", data, koff + 60)
            if msz and not any(
                s[0] <= mva and mva + msz <= s[1] and (mprot & ~s[5]) == 0
                and (mfs == 0 or (mva - s[0] + mfs <= s[3] and mfo == s[2] + mva - s[0]))
                for s in segments
            ):
                fail(f"Kernel member segment at {mva:#x} not covered by a top-level segment")
        if c == 5:  # LC_UNIXTHREAD
            flavor, count = struct.unpack_from("<II", data, koff + 8)
            if flavor == 6 and count == 68:
                entry_pc, = struct.unpack_from("<Q", data, koff + 16 + 32 * 8)
        koff += csz
    if not entry_pc or not (min_va <= entry_pc < max_va):
        fail(f"Invalid kernel entry PC {entry_pc}")

    n_member_segs = verify_member_segments_non_overlapping(data)

    print(
        f"[OK] KC verified: {len(data)/(1024*1024):.2f} MiB file, VA span {span/(1024*1024):.2f} MiB "
        f"({len(fileset_entries)} fileset entries, {n_member_segs} non-overlapping member segments, entry PC={entry_pc:#x})"
    )


def parse_adt_node(buf: bytes, offset: int = 0):
    nprops, nchildren = struct.unpack_from("<II", buf, offset)
    cur = offset + 8
    props = {}
    for _ in range(nprops):
        raw_name, length = struct.unpack_from("<32sI", buf, cur)
        cur += 36
        key = raw_name.split(b"\0", 1)[0].decode("ascii")
        val = buf[cur : cur + length]
        cur += length + ((-length) % 4)
        props[key] = val
    children = {}
    for _ in range(nchildren):
        child, cur = parse_adt_node(buf, cur)
        cname = child["props"]["name"].split(b"\0", 1)[0].decode("ascii")
        children[cname] = child
    return {"props": props, "children": children}, cur


def verify_adt(data: bytes):
    root, end = parse_adt_node(data, 0)
    if end != len(data):
        fail(f"ADT trailing bytes: parsed {end} of {len(data)}")
    chosen = root["children"].get("chosen")
    if not chosen:
        fail("ADT missing /chosen")
    bmh = chosen["props"].get("boot-manifest-hash")
    if bmh is None or len(bmh) != 48:
        fail("ADT /chosen/boot-manifest-hash missing or != 48 bytes")
    mmap = chosen["children"].get("memory-map")
    if not mmap:
        fail("ADT missing /chosen/memory-map")
    for prop_name in ("TrustCache", "RAMDisk"):
        val = mmap["props"].get(prop_name)
        if val != bytes(16):
            fail(f"ADT /chosen/memory-map/{prop_name} must be 16 zero bytes, got {val!r}")
    cpus = root["children"].get("cpus")
    if not cpus or len(cpus["children"]) != 12:
        fail("ADT /cpus does not have 12 Oryon CPU nodes")
    print(f"[OK] ADT verified: {len(data)} bytes (/chosen/boot-manifest-hash + TrustCache/RAMDisk placeholders + 12 CPUs)")


def verify_trustcache(data: bytes) -> set[bytes]:
    if len(data) < 8:
        fail("TrustCache bundle too small")
    count, = struct.unpack_from("<I", data, 0)
    if count == 0 or len(data) < 4 + 4 * count:
        fail("TrustCache invalid module count")
    offsets = struct.unpack_from(f"<{count}I", data, 4)
    if offsets[0] < 4 + 4 * count:
        fail("TrustCache first module overlaps header")

    all_hashes = set()
    for idx, start in enumerate(offsets):
        end = offsets[idx + 1] if idx + 1 < count else len(data)
        if end <= start or end - start < 24:
            fail(f"TrustCache module {idx} invalid bounds")
        mod = data[start:end]
        ver, = struct.unpack_from("<I", mod, 0)
        entries, = struct.unpack_from("<I", mod, 20)
        if ver != 2 or len(mod) != 24 + entries * 24:
            fail(f"TrustCache module {idx} not valid v2 (ver={ver}, len={len(mod)}, entries={entries})")
        prev = None
        for e in range(entries):
            h = mod[24 + e * 24 : 24 + e * 24 + 20]
            if prev is not None and h <= prev:
                fail(f"TrustCache module {idx} hashes not strictly ascending at index {e}")
            prev = h
            all_hashes.add(h)
    print(f"[OK] TrustCache verified: {len(data)} bytes, {count} v2 modules, {len(all_hashes)} total trusted CDHashes")
    return all_hashes


def verify_macho_el0(blob: bytes, label: str, trusted_hashes: set[bytes]):
    magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags, _ = struct.unpack_from("<8I", blob, 0)
    if magic != 0xFEEDFACF or cputype != 0x0100000C or filetype != 2:
        fail(f"{label}: invalid Mach-O header")
    has_unixthread = False
    hard_pagezero = False
    cs_range = None
    off = 32
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<II", blob, off)
        if cmd == 0x19:  # LC_SEGMENT_64
            vmaddr, vmsize = struct.unpack_from("<QQ", blob, off + 24)
            maxprot, initprot = struct.unpack_from("<ii", blob, off + 56)
            if vmaddr == 0 and vmsize >= 0x100000000 and maxprot == 0 and initprot == 0:
                hard_pagezero = True
        elif cmd == 5:  # LC_UNIXTHREAD
            has_unixthread = True
        elif cmd == 0x10000028:  # LC_MAIN
            fail(f"{label}: unexpected LC_MAIN (would require dyld)")
        elif cmd == 0x0E:  # LC_LOAD_DYLINKER
            fail(f"{label}: unexpected LC_LOAD_DYLINKER")
        elif cmd == 0x1D:  # LC_CODE_SIGNATURE
            cs_off, cs_len = struct.unpack_from("<II", blob, off + 8)
            cs_range = (cs_off, cs_len)
        off += cmdsize

    if not has_unixthread:
        fail(f"{label}: missing LC_UNIXTHREAD")
    # XNU load_machfile(): arm64 64-bit binaries need a hard page zero over 0..4 GiB, else LOAD_BADMACHO
    if not hard_pagezero:
        fail(f"{label}: no __PAGEZERO at vmaddr 0 covering 4 GiB (load_machfile LOAD_BADMACHO)")
    if not cs_range:
        fail(f"{label}: missing LC_CODE_SIGNATURE")

    cs_off, cs_len = cs_range
    sb = blob[cs_off : cs_off + cs_len]
    sb_magic, sb_len, sb_count = struct.unpack_from(">III", sb, 0)
    if sb_magic != 0xFADE0CC0 or sb_len != cs_len or sb_count < 1:
        fail(f"{label}: bad EmbeddedSignature SuperBlob")
    slot_type, cd_rel = struct.unpack_from(">II", sb, 12)
    cd_magic, cd_len, cd_ver, cd_flags, hash_off, ident_off, n_spec, n_code, code_limit = struct.unpack_from(
        ">9I", sb, cd_rel
    )
    hash_size, hash_type, platform, page_shift = struct.unpack_from(">4B", sb, cd_rel + 36)
    if cd_magic != 0xFADE0C02 or hash_type != 2 or page_shift != 12:
        fail(f"{label}: CodeDirectory not SHA-256 / 4K pageSize")
    if code_limit != cs_off:
        fail(f"{label}: codeLimit ({code_limit}) != cs_off ({cs_off})")

    cd_bytes = sb[cd_rel : cd_rel + cd_len]
    for i in range(n_code):
        p0 = i * PAGE_4K
        p1 = min(p0 + PAGE_4K, code_limit)
        expected = hashlib.sha256(blob[p0:p1]).digest()
        recorded = cd_bytes[hash_off + i * 32 : hash_off + (i + 1) * 32]
        if expected != recorded:
            fail(f"{label}: page {i} SHA-256 mismatch in CodeDirectory")

    cdhash = hashlib.sha256(cd_bytes).digest()[:20]
    if cdhash not in trusted_hashes:
        fail(f"{label}: CDHash {cdhash.hex()} NOT found in kc-x1e.macho.trustcache!")
    print(f"[OK] EL0 binary {label} verified: {len(blob)}B, LC_UNIXTHREAD, {n_code}x 4K pages hashed, CDHash={cdhash.hex()} trusted")


def verify_ramdisk(data: bytes, trusted_hashes: set[bytes]):
    if len(data) < 8192 or (len(data) & 4095) != 0 or len(data) > 32 * 1024 * 1024:
        fail(f"RAMDisk invalid size {len(data)}")
    magic, version, count, l_off, l_sz, t_off, t_sz = struct.unpack_from("<8sIIQQQQ", data, 0)
    if magic != b"N4KROOT\x00" or version != 1 or count != 2:
        fail(f"RAMDisk bad N4KROOT header: {magic!r} v{version} count={count}")
    if l_off != 4096 or (t_off & 4095) != 0 or l_off + l_sz > t_off or t_off + t_sz > len(data):
        fail("RAMDisk N4KROOT offsets violate mockfs_mountroot constraints")

    verify_macho_el0(data[l_off : l_off + l_sz], "/sbin/launchd", trusted_hashes)
    verify_macho_el0(data[t_off : t_off + t_sz], "/probe.bin", trusted_hashes)
    print(f"[OK] N4KROOT RAMDisk verified: {len(data)} bytes (4K-aligned)")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--kc-only", type=Path, help="Verify only an MH_FILESET KC binary (incl. member segment non-overlap)")
    parser.add_argument("--trustcache-only", type=Path, help="Verify only a v2 TrustCache bundle")
    args = parser.parse_args()
    if args.kc_only is not None:
        if not args.kc_only.is_file():
            fail(f"Missing KC artifact: {args.kc_only}")
        verify_kc(args.kc_only.read_bytes())
        return
    if args.trustcache_only is not None:
        if not args.trustcache_only.is_file():
            fail(f"Missing TrustCache artifact: {args.trustcache_only}")
        verify_trustcache(args.trustcache_only.read_bytes())
        return
    for p in (KC_PATH, ADT_PATH, TC_PATH, RD_PATH):
        if not p.is_file():
            fail(f"Missing required artifact: {p}")
    verify_kc(KC_PATH.read_bytes())
    verify_adt(ADT_PATH.read_bytes())
    trusted = verify_trustcache(TC_PATH.read_bytes())
    verify_ramdisk(RD_PATH.read_bytes(), trusted)
    print("\n=== ALL STAGE 1.3 OFFLINE CHECKS PASSED 100% ===")


if __name__ == "__main__":
    main()
