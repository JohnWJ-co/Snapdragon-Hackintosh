#!/usr/bin/env python3
"""Host regression tests for MH_FILESET KC member-segment overlap detection & legacy keep filtering.

Reproduces the legacy kc27.bin boot panic where DEVELOPMENT com.apple.kernel __TEXT_EXEC
(0xfffffff009dcc000..0xfffffff00a854000) overlapped com.apple.filesystems.smbfs __TEXT_EXEC
(covering kmod_info->start 0xfffffff009e8f2d0), and verifies all guard layers:
  1. verify_stage1_kc.find_member_segment_overlaps / verify_member_segments_non_overlapping / verify_kc
  2. Non-overlapping multi-member KC with shared __LINKEDIT
  3. 1-byte overlap vs zero-gap adjacency across __DATA / __DATA_CONST / nested spans
  4. build-kc-x1e.sh legacy/26C60/X1E_KEEP_NETFS filter rules & kc_layout_x1e.py keep injection
"""
import io
import os
import re
import struct
import subprocess
import sys
import tempfile
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent
ROOT = SCRIPT_DIR.parents[1]
sys.path.insert(0, str(SCRIPT_DIR))

import kc_layout_x1e  # noqa: E402
import verify_stage1_kc  # noqa: E402

MH_MAGIC_64 = 0xFEEDFACF
CPU_TYPE_ARM64 = 0x0100000C
CPU_SUBTYPE_ARM64E = 0x80000002
MH_EXECUTE = 2
MH_KEXT_BUNDLE = 11
MH_FILESET = 12
MH_DYLIB_IN_CACHE = 0x80000000
LC_SEGMENT_64 = 0x19
LC_UNIXTHREAD = 0x5
LC_FILESET_ENTRY = 0x80000035

BASE_VA = 0xFFFFFFF007000000


def _pad8(n: int) -> int:
    return (n + 7) & ~7


def _pack_segment_64(name: str, vmaddr: int, vmsize: int, fileoff: int, filesize: int, prot: int = 7) -> bytes:
    name_b = name.encode("ascii")[:16].ljust(16, b"\0")
    return struct.pack(
        "<II16sQQQQIIII",
        LC_SEGMENT_64,
        72,
        name_b,
        vmaddr,
        vmsize,
        fileoff,
        filesize,
        prot,
        prot,
        0,
        0,
    )


def _pack_unixthread(entry_pc: int) -> bytes:
    # flavor=6 (ARM_THREAD_STATE64), count=68 uint32 words; pc is word offset 32*2 = 64 (byte offset 32*8)
    state = bytearray(68 * 4)
    struct.pack_into("<Q", state, 32 * 8, entry_pc)
    return struct.pack("<IIII", LC_UNIXTHREAD, 16 + len(state), 6, 68) + bytes(state)


def _pack_fileset_entry(entry_id: str, vmaddr: int, fileoff: int) -> bytes:
    raw = entry_id.encode("ascii") + b"\0"
    cmdsize = _pad8(32 + len(raw))
    return struct.pack("<IIQQII", LC_FILESET_ENTRY, cmdsize, vmaddr, fileoff, 32, 0) + raw.ljust(cmdsize - 32, b"\0")


def _pack_member_header(
    filetype: int,
    segments: list[tuple[str, int, int, int, int, int]],
    entry_pc: int | None = None,
) -> bytes:
    cmds = bytearray()
    ncmds = 0
    for seg in segments:
        cmds += _pack_segment_64(*seg)
        ncmds += 1
    if entry_pc is not None:
        cmds += _pack_unixthread(entry_pc)
        ncmds += 1
    flags = MH_DYLIB_IN_CACHE if filetype == MH_EXECUTE else 0
    hdr = struct.pack(
        "<8I",
        MH_MAGIC_64,
        CPU_TYPE_ARM64,
        CPU_SUBTYPE_ARM64E,
        filetype,
        ncmds,
        len(cmds),
        flags,
        0,
    )
    return hdr + bytes(cmds)


def build_synthetic_kc(
    member_specs: list[tuple[str, int, list[tuple[str, int, int]]]],
    shared_linkedit: tuple[int, int] = (0xFFFFFFF00C000000, 0x4000),
    entry_pc: int = 0xFFFFFFF009DCC000,
) -> bytes:
    """Build a minimal valid MH_FILESET KC image with custom member segment VAs.

    Each member_spec is (bundle_id, filetype, [(segname, vmaddr, vmsize), ...]).
    All members are also given the shared __LINKEDIT segment to test its exemption.
    """
    hdr_region_off = 0x4000
    cur_foff = hdr_region_off
    member_blobs = []
    fileset_cmds = bytearray()

    for bundle_id, filetype, segs in member_specs:
        full_segs = [(sn, va, sz, 0, 0, 7) for sn, va, sz in segs]
        if shared_linkedit is not None:
            full_segs.append(("__LINKEDIT", shared_linkedit[0], shared_linkedit[1], 0, 0, 1))
        blob = _pack_member_header(filetype, full_segs, entry_pc=entry_pc if bundle_id == "com.apple.kernel" else None)
        blob = blob.ljust(_pad8(len(blob)), b"\0")
        m_va = BASE_VA + cur_foff
        member_blobs.append((cur_foff, blob))
        fileset_cmds += _pack_fileset_entry(bundle_id, m_va, cur_foff)
        cur_foff += len(blob)

    total_file_size = max(cur_foff + 0x1000, 0x8000)
    # Top-level segments: cover member headers at BASE_VA..BASE_VA+total_file_size and a large VA span for all member segments.
    top_segs = [
        _pack_segment_64("__TEXT", BASE_VA, total_file_size, 0, total_file_size, 7),
        _pack_segment_64("__ALL_MEMBERS", BASE_VA + total_file_size, 0x06000000, 0, 0, 7),
    ]
    top_cmds = b"".join(top_segs) + bytes(fileset_cmds)
    ncmds = len(top_segs) + len(member_specs)
    top_hdr = struct.pack(
        "<8I",
        MH_MAGIC_64,
        CPU_TYPE_ARM64,
        CPU_SUBTYPE_ARM64E,
        MH_FILESET,
        ncmds,
        len(top_cmds),
        0,
        0,
    )
    assert len(top_hdr) + len(top_cmds) <= hdr_region_off

    img = bytearray(total_file_size)
    img[0 : len(top_hdr)] = top_hdr
    img[len(top_hdr) : len(top_hdr) + len(top_cmds)] = top_cmds
    for foff, blob in member_blobs:
        img[foff : foff + len(blob)] = blob
    return bytes(img)


REQUIRED_STUB_KEXTS = [
    ("com.x1e.driver.SoftwareAES", 0xFFFFFFF007100000, 0x4000),
    ("com.apple.kec.corecrypto", 0xFFFFFFF007110000, 0x4000),
    ("com.apple.kec.pthread", 0xFFFFFFF007120000, 0x4000),
    ("com.apple.security.AppleImage4", 0xFFFFFFF007130000, 0x4000),
    ("com.apple.driver.AppleMobileFileIntegrity", 0xFFFFFFF007140000, 0x4000),
    ("com.apple.filesystems.apfs", 0xFFFFFFF007150000, 0x4000),
    ("com.apple.filesystems.hfs.kext", 0xFFFFFFF007160000, 0x4000),
]


def _base_members() -> list[tuple[str, int, list[tuple[str, int, int]]]]:
    return [
        (bid, MH_KEXT_BUNDLE, [("__TEXT_EXEC", va, sz)])
        for bid, va, sz in REQUIRED_STUB_KEXTS
    ]


def test_case1_reproduce_legacy_kernel_smbfs_overlap() -> None:
    """Case 1: Exact legacy kc27.bin overlap between DEVELOPMENT com.apple.kernel and smbfs __TEXT_EXEC."""
    members = _base_members() + [
        (
            "com.apple.kernel",
            MH_EXECUTE,
            [
                ("__TEXT_EXEC", 0xFFFFFFF009DCC000, 0x00A88000),  # 0x9dcc000..0xa854000
                ("__DATA", 0xFFFFFFF00AA5C000, 0x00184000),
            ],
        ),
        (
            "com.apple.filesystems.smbfs",
            MH_KEXT_BUNDLE,
            [
                ("__TEXT_EXEC", 0xFFFFFFF009E80000, 0x00080000),  # covers 0xfffffff009e8f2d0!
                ("__DATA", 0xFFFFFFF00AE1C000, 0x00004000),
            ],
        ),
    ]
    kc = build_synthetic_kc(members)

    overlaps, count = verify_stage1_kc.find_member_segment_overlaps(kc)
    assert count == len(REQUIRED_STUB_KEXTS) + 4
    assert len(overlaps) == 1
    msg = verify_stage1_kc.format_member_overlaps(overlaps)
    assert "com.apple.kernel" in msg
    assert "com.apple.filesystems.smbfs" in msg
    assert "__TEXT_EXEC" in msg
    assert "0xfffffff009dcc000" in msg and "0xfffffff009e80000" in msg

    # verify_member_segments_non_overlapping() and verify_kc() must both hard-fail (exit 1)
    for fn in (verify_stage1_kc.verify_member_segments_non_overlapping, verify_stage1_kc.verify_kc):
        err = io.StringIO()
        try:
            with redirect_stderr(err):
                fn(kc)
        except SystemExit as exc:
            assert exc.code == 1
        else:
            raise AssertionError(f"{fn.__name__} unexpectedly succeeded on overlapping KC")
        out = err.getvalue()
        assert "com.apple.kernel" in out and "com.apple.filesystems.smbfs" in out and "__TEXT_EXEC" in out


def test_case2_non_overlapping_with_shared_linkedit() -> None:
    """Case 2: Clean multi-member KC sharing __LINKEDIT must pass both checks."""
    members = _base_members() + [
        (
            "com.apple.kernel",
            MH_EXECUTE,
            [
                ("__DATA_CONST", 0xFFFFFFF007818000, 0x00168000),
                ("__TEXT_EXEC", 0xFFFFFFF009DCC000, 0x00A88000),
                ("__DATA", 0xFFFFFFF00AA5C000, 0x00184000),
            ],
        ),
        (
            "com.x1e.driver.GopDisplay",
            MH_KEXT_BUNDLE,
            [
                ("__TEXT_EXEC", 0xFFFFFFF008000000, 0x00040000),
                ("__DATA", 0xFFFFFFF00ACDC000, 0x00020000),
            ],
        ),
        (
            "com.x1e.driver.Camera",
            MH_KEXT_BUNDLE,
            [
                ("__TEXT_EXEC", 0xFFFFFFF008040000, 0x00010000),
                ("__DATA", 0xFFFFFFF00ACFC000, 0x00004000),
            ],
        ),
    ]
    kc = build_synthetic_kc(members, shared_linkedit=(0xFFFFFFF00C000000, 0x100000))
    overlaps, count = verify_stage1_kc.find_member_segment_overlaps(kc)
    assert overlaps == [], f"Unexpected overlaps: {overlaps}"
    assert count == len(REQUIRED_STUB_KEXTS) + 7
    out = io.StringIO()
    with redirect_stdout(out):
        verify_stage1_kc.verify_kc(kc)
    assert "non-overlapping member segments" in out.getvalue()

    # Also verify CLI --kc-only passes on valid KC and fails on overlapping KC
    with tempfile.TemporaryDirectory() as td:
        good_p = Path(td) / "good.macho"
        good_p.write_bytes(kc)
        r_ok = subprocess.run(
            [sys.executable, str(SCRIPT_DIR / "verify_stage1_kc.py"), "--kc-only", str(good_p)],
            capture_output=True, text=True,
        )
        assert r_ok.returncode == 0, f"--kc-only failed on valid KC: {r_ok.stderr}"
        assert "non-overlapping member segments" in r_ok.stdout

        bad_kc = build_synthetic_kc(
            _base_members()
            + [
                ("com.apple.kernel", MH_EXECUTE, [("__TEXT_EXEC", 0xFFFFFFF009DCC000, 0x00A88000)]),
                ("com.apple.filesystems.smbfs", MH_KEXT_BUNDLE, [("__TEXT_EXEC", 0xFFFFFFF009E80000, 0x00080000)]),
            ]
        )
        bad_p = Path(td) / "bad.macho"
        bad_p.write_bytes(bad_kc)
        r_bad = subprocess.run(
            [sys.executable, str(SCRIPT_DIR / "verify_stage1_kc.py"), "--kc-only", str(bad_p)],
            capture_output=True, text=True,
        )
        assert r_bad.returncode != 0
        assert "com.apple.filesystems.smbfs" in r_bad.stderr and "__TEXT_EXEC" in r_bad.stderr


def test_case3_one_byte_overlap_vs_zero_gap_adjacency() -> None:
    """Case 3: 1-byte overlap on __DATA/__DATA_CONST and nested intervals fail; exact adjacency passes."""
    # 3a. Exact zero-gap adjacency (left_end == right_start) on __DATA and __DATA_CONST -> PASS
    adj_members = _base_members() + [
        (
            "com.apple.kernel",
            MH_EXECUTE,
            [
                ("__DATA_CONST", 0xFFFFFFF007818000, 0x10000),
                ("__TEXT_EXEC", 0xFFFFFFF009DCC000, 0x10000),
                ("__DATA", 0xFFFFFFF00AA5C000, 0x10000),
            ],
        ),
        (
            "com.apple.filesystems.nfs",
            MH_KEXT_BUNDLE,
            [
                ("__DATA_CONST", 0xFFFFFFF007828000, 0x4000),  # adjacent to kernel __DATA_CONST
                ("__TEXT_EXEC", 0xFFFFFFF009DBC000, 0x10000),  # adjacent below kernel __TEXT_EXEC
                ("__DATA", 0xFFFFFFF00AA6C000, 0x4000),        # adjacent to kernel __DATA
            ],
        ),
    ]
    overlaps, _ = verify_stage1_kc.find_member_segment_overlaps(build_synthetic_kc(adj_members))
    assert overlaps == []

    # 3b. 1-byte overlap on __DATA -> FAIL
    data_overlap_members = _base_members() + [
        (
            "com.apple.kernel",
            MH_EXECUTE,
            [
                ("__TEXT_EXEC", 0xFFFFFFF009DCC000, 0x10000),
                ("__DATA", 0xFFFFFFF00AA5C000, 0x10001),  # 1 byte into nfs __DATA
            ],
        ),
        (
            "com.apple.filesystems.nfs",
            MH_KEXT_BUNDLE,
            [
                ("__DATA", 0xFFFFFFF00AA6C000, 0x4000),
            ],
        ),
    ]
    overlaps, _ = verify_stage1_kc.find_member_segment_overlaps(build_synthetic_kc(data_overlap_members))
    assert len(overlaps) == 1
    msg = verify_stage1_kc.format_member_overlaps(overlaps)
    assert "com.apple.kernel __DATA" in msg and "com.apple.filesystems.nfs __DATA" in msg

    # 3c. 1-byte overlap on __DATA_CONST -> FAIL
    dc_overlap_members = _base_members() + [
        (
            "com.apple.kernel",
            MH_EXECUTE,
            [
                ("__DATA_CONST", 0xFFFFFFF007818000, 0x10000),
                ("__TEXT_EXEC", 0xFFFFFFF009DCC000, 0x10000),
            ],
        ),
        (
            "com.apple.kext.triggers",
            MH_KEXT_BUNDLE,
            [
                ("__DATA_CONST", 0xFFFFFFF007827FFF, 0x4000),  # overlaps last byte of kernel __DATA_CONST
            ],
        ),
    ]
    overlaps, _ = verify_stage1_kc.find_member_segment_overlaps(build_synthetic_kc(dc_overlap_members))
    assert len(overlaps) == 1
    msg = verify_stage1_kc.format_member_overlaps(overlaps)
    assert "com.apple.kernel __DATA_CONST" in msg and "com.apple.kext.triggers __DATA_CONST" in msg

    # 3d. Nested interval + second overlapping kext (sweep must catch BOTH!)
    nested_members = _base_members() + [
        (
            "com.apple.kernel",
            MH_EXECUTE,
            [("__TEXT_EXEC", 0xFFFFFFF009DCC000, 0x200000)],
        ),
        (
            "com.apple.filesystems.smbfs",
            MH_KEXT_BUNDLE,
            [("__TEXT_EXEC", 0xFFFFFFF009DD0000, 0x10000)],  # strictly inside kernel
        ),
        (
            "com.apple.kext.triggers",
            MH_KEXT_BUNDLE,
            [("__TEXT_EXEC", 0xFFFFFFF009DF0000, 0x10000)],  # also inside kernel, disjoint from smbfs
        ),
    ]
    overlaps, _ = verify_stage1_kc.find_member_segment_overlaps(build_synthetic_kc(nested_members))
    assert len(overlaps) == 2
    msg = verify_stage1_kc.format_member_overlaps(overlaps)
    assert "com.apple.filesystems.smbfs" in msg and "com.apple.kext.triggers" in msg


def _eval_build_kc_keep_filter(
    profile: str,
    keep_fairplay: str = "0",
    keep_netfs: str = "0",
    extra_keep_lines: tuple[str, ...] = (),
) -> tuple[list[str], str]:
    """Execute the exact KEEP_KEXTS filter snippet extracted from build-kc-x1e.sh."""
    script = (ROOT / "tools/stage1-kc/build-kc-x1e.sh").read_text()
    m = re.search(
        r"(KEEP_FILTER_FAIRPLAY=0\n.*?^EXTRA_DI=\(.*?^\))",
        script,
        re.S | re.M,
    )
    assert m, "Could not locate KEEP_FILTER_FAIRPLAY..EXTRA_DI block in build-kc-x1e.sh"
    snippet = m.group(1)
    with tempfile.TemporaryDirectory() as td:
        if extra_keep_lines:
            eval_root = Path(td)
            keep_dir = eval_root / "tools/stage1-kc"
            keep_dir.mkdir(parents=True)
            base_keep = (ROOT / "tools/stage1-kc/kc-keep-x1e.txt").read_text()
            keep_dir.joinpath("kc-keep-x1e.txt").write_text(
                base_keep.rstrip("\n") + "\n" + "\n".join(extra_keep_lines) + "\n"
            )
        else:
            eval_root = ROOT
        cmd = f"""
set -euo pipefail
ROOT={str(eval_root)!r}
X1E_KC_PROFILE={profile!r}
X1E_KEEP_FAIRPLAY={keep_fairplay!r}
X1E_KEEP_NETFS={keep_netfs!r}
{snippet}
echo "---KEEPS---"
printf '%s\\n' "${{KEEP_KEXTS[@]}}"
"""
        res = subprocess.run(["bash", "-c", cmd], capture_output=True, text=True, check=True)
    header, _, body = res.stdout.partition("---KEEPS---\n")
    keeps = [line.strip() for line in body.splitlines() if line.strip()]
    return keeps, header


def test_case4_build_script_filter_and_layout_extra_keeps() -> None:
    """Case 4: Verify legacy/26C60/opt-in filtering in build-kc-x1e.sh and kc_layout_x1e.py keep injection."""
    netfs_entries = ("com.apple.filesystems.smbfs", "com.apple.filesystems.nfs")

    # 4a. legacy default filters FairPlayIOKit (real keep file) and smbfs/nfs (when present in keep file)
    real_legacy_keeps, _ = _eval_build_kc_keep_filter("legacy")
    assert "com.apple.driver.FairPlayIOKit" not in real_legacy_keeps
    assert "com.apple.filesystems.apfs" in real_legacy_keeps

    legacy_keeps, legacy_log = _eval_build_kc_keep_filter("legacy", extra_keep_lines=netfs_entries)
    assert "com.apple.driver.FairPlayIOKit" not in legacy_keeps
    assert "com.apple.filesystems.smbfs" not in legacy_keeps
    assert "com.apple.filesystems.nfs" not in legacy_keeps
    assert "com.apple.filesystems.apfs" in legacy_keeps
    assert "X1E_KEEP_NETFS=1" in legacy_log

    # 4b. 26C60 retains FairPlayIOKit, smbfs, nfs
    keeps_26c60, log_26c60 = _eval_build_kc_keep_filter("26C60", extra_keep_lines=netfs_entries)
    assert "com.apple.driver.FairPlayIOKit" in keeps_26c60
    assert "com.apple.filesystems.smbfs" in keeps_26c60
    assert "com.apple.filesystems.nfs" in keeps_26c60
    assert "Filtering com.apple.filesystems" not in log_26c60

    # 4c. legacy with X1E_KEEP_NETFS=1 retains smbfs & nfs (still guarded by overlap checks)
    optin_keeps, optin_log = _eval_build_kc_keep_filter("legacy", keep_netfs="1", extra_keep_lines=netfs_entries)
    assert "com.apple.filesystems.smbfs" in optin_keeps
    assert "com.apple.filesystems.nfs" in optin_keeps
    assert "com.apple.driver.FairPlayIOKit" not in optin_keeps
    assert "Filtering com.apple.filesystems" not in optin_log

    # 4c2. legacy with X1E_KEEP_FAIRPLAY=1 retains FairPlayIOKit while keeping smbfs/nfs filtered
    fp_keeps, _ = _eval_build_kc_keep_filter("legacy", keep_fairplay="1", extra_keep_lines=netfs_entries)
    assert "com.apple.driver.FairPlayIOKit" in fp_keeps
    assert "com.apple.filesystems.smbfs" not in fp_keeps
    assert "com.apple.filesystems.nfs" not in fp_keeps

    # 4c3. verify X1EBluetooth is linked immediately before X1EWifi to avoid __DATA gap fragmentation
    build_script = (ROOT / "tools/stage1-kc/build-kc-x1e.sh").read_text()
    bt_pos = build_script.find('"$BT_OUT/X1EBluetooth.json"')
    wifi_pos = build_script.find('"$WIFI_OUT/X1EWifi.json"')
    assert 0 < bt_pos < wifi_pos, "X1EBluetooth.json must be linked before X1EWifi.json in build-kc-x1e.sh"

    # 4d. kc_layout_x1e.py parses --keep-id, --keep-file, and X1E_LAYOUT_KEEP_LIST cleanly
    with tempfile.TemporaryDirectory() as td:
        kf = Path(td) / "keep.txt"
        kf.write_text("# comment\ncom.apple.filesystems.smbfs\n\ncom.apple.filesystems.nfs # inline\n")
        cleaned, extra = kc_layout_x1e.parse_extra_keeps(
            [
                "/fake/dvm",
                "/fake/kc27.bin",
                "/fake/kernel.macho",
                "--write",
                "/tmp/seg.sh",
                "--keep-file",
                str(kf),
                "--keep-id",
                "com.apple.filesystems.lifs",
                "--keep-id=com.apple.filesystems.smbfs",  # duplicate
            ],
            env={"X1E_LAYOUT_KEEP_LIST": "com.apple.driver.DiskImages\ncom.apple.filesystems.nfs\n"},
        )
        assert cleaned == ["/fake/dvm", "/fake/kc27.bin", "/fake/kernel.macho", "--write", "/tmp/seg.sh"]
        assert extra == [
            "com.apple.filesystems.smbfs",
            "com.apple.filesystems.nfs",
            "com.apple.filesystems.lifs",
            "com.apple.driver.DiskImages",
        ]

    # 4e. kc_layout_x1e.py injects extra keeps into kc27-layout.py and flags CONFLICT on overlap
    fake_layout_src = (
        "ROOT = None\n"
        "def run_check(used_map, k_range):\n"
        "    roots = (ROOT / 'configs/kc-keep.txt').read_text().split()\n"
        "    hits = [n for n in roots for s, e in used_map.get(n, []) if s < k_range[1] and k_range[0] < e]\n"
        "    if hits:\n"
        "        raise SystemExit(f'CONFLICT kexts {sorted(set(hits))}')\n"
        "    return 'ok'\n"
    )
    patched = kc_layout_x1e.inject_extra_keeps(fake_layout_src, ["com.apple.filesystems.smbfs"])
    assert "com.apple.filesystems.smbfs" in patched

    class _FakePath:
        def __truediv__(self, _other):
            return self

        def read_text(self):
            return "com.apple.filesystems.apfs\n"

    ns = {}
    exec(compile(patched, "<fake-kc27-layout>", "exec"), ns)
    ns["ROOT"] = _FakePath()
    used_map = {
        "com.apple.filesystems.apfs": [(0x00150000, 0x00200000)],
        "com.apple.filesystems.smbfs": [(0x02E80000, 0x02F00000)],
    }
    # Without smbfs overlap (kernel above smbfs) -> ok
    assert ns["run_check"](used_map, (0x02F00000, 0x03854000)) == "ok"
    # With DEVELOPMENT kernel __TEXT_EXEC (0x2dcc000..0x3854000) overlapping smbfs -> SystemExit CONFLICT!
    try:
        ns["run_check"](used_map, (0x02DCC000, 0x03854000))
    except SystemExit as exc:
        assert "com.apple.filesystems.smbfs" in str(exc)
    else:
        raise AssertionError("Injected kc27-layout check failed to detect smbfs overlap")


def main() -> int:
    test_case1_reproduce_legacy_kernel_smbfs_overlap()
    test_case2_non_overlapping_with_shared_linkedit()
    test_case3_one_byte_overlap_vs_zero_gap_adjacency()
    test_case4_build_script_filter_and_layout_extra_keeps()
    print("test_kc_member_overlap: ALL PASS (4/4 test groups)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
