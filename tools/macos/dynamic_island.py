#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Stage an on-demand Dynamic Island bundle and trust cache module for 26C60.

Only writes under build/. Use a complete System volume as input. See install.md §6.2.
"""
import argparse
import plistlib
import re
import struct
import subprocess
import tempfile
import uuid
from pathlib import Path

OUTPUT = Path(__file__).resolve().parents[2] / 'build/dynamic-island'
EXECUTABLE = Path('Contents/MacOS/MenuBarAgent')
# Offsets relative to the start of the 26C60 arm64e slice (__TEXT at 0x100000000).
PATCHES = (
    # CenterHUDSensorCoveringViewComponent: skip the physical sensor mask.
    (0x1B7BFC, 0xB0002BA8, 0x14000072),
    # CenterHUDPrimaryInertZoneModelComponent: zero size/radius, keep position.
    (0x13A644, 0x91134274, 0x4F00E400),
    (0x13A650, 0x91028288, 0x9115C268),
    (0x13A65C, 0x91050288, 0x91184268),
    (0x13A668, 0xFD48CA60, 0x4F00E400),
)


def patched_binary(data):
    if len(data) != 16_057_024 or struct.unpack_from('>II', data) != (0xCAFEBABE, 2):
        raise ValueError('expected the original 26C60 two-slice MenuBarAgent')
    # The Yoga runs arm64e. Leave the arm64e.x1 instructions alone.
    slices = {}
    for pos in (8, 28):
        cpu, subtype, start, size, _ = struct.unpack_from('>5I', data, pos)
        if cpu != 0x0100000C or size < 32 or start + size > len(data):
            raise ValueError('unexpected architecture or slice bounds')
        if struct.unpack_from('<4I', data, start) != (0xFEEDFACF, cpu, subtype, 2):
            raise ValueError('unexpected Mach-O slice')
        slices[subtype & 0xFFFFFF] = (start, start + size)
    if slices.keys() != {2, 12}:
        raise ValueError('expected arm64e and arm64e.x1')
    base, end = slices[2]
    if base != 0x4000 or end > slices[12][0]:
        raise ValueError('unexpected 26C60 arm64e layout')
    for offset, original, _ in PATCHES:
        if base + offset + 4 > end or struct.unpack_from('<I', data, base + offset)[0] != original:
            raise ValueError(f'original instruction mismatch at arm64e + {offset:#x}')
    result = bytearray(data)
    for offset, _, replacement in PATCHES:
        struct.pack_into('<I', result, base + offset, replacement)
    return result


def cdhash(app, arch):
    info = subprocess.check_output(
        ['/usr/bin/codesign', '-d', '--verbose=4', '--arch', arch, app],
        stderr=subprocess.STDOUT, text=True,
    )
    match = re.search(r'^CDHash=([0-9a-fA-F]{40})$', info, re.MULTILINE)
    if not match or 'Hash type=sha256 size=32' not in info or 'Info.plist entries=' not in info:
        raise ValueError(f'{arch}: expected a SHA-256 bundle signature bound to Info.plist')
    return bytes.fromhex(match[1])


def trust_module(app):
    hashes = sorted({cdhash(app, arch) for arch in ('arm64e', 'arm64e.x1')})
    if len(hashes) != 2:
        raise ValueError('expected distinct CDHashes for both architectures')
    header = struct.pack('<I16sI', 2, uuid.uuid4().bytes, len(hashes))
    return header + b''.join(struct.pack('<20sB3x', h, 2) for h in hashes)


def prepare(system, check_only, output=OUTPUT):
    core = system / 'System/Library/CoreServices'
    build = plistlib.loads((core / 'SystemVersion.plist').read_bytes())['ProductBuildVersion']
    if build != '26C60':
        raise ValueError(f'unsupported system build {build}, expected 26C60')
    source = core / 'MenuBarAgent.app'
    binary = source / EXECUTABLE
    if binary.resolve() != binary.absolute() or not (source / 'Contents/Info.plist').is_file():
        raise ValueError('expected a complete MenuBarAgent.app without executable path symlinks')
    patched = patched_binary(binary.read_bytes())
    print('26C60 arm64e: all five original instructions match')
    if check_only:
        return
    if output.exists() or output.is_symlink():
        raise ValueError(f'move the previous output aside first: {output}')
    verify = ['/usr/bin/codesign', '--verify', '--strict', '--all-architectures']
    subprocess.run([*verify, source], check=True)
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output.parent) as tmp:
        staged = Path(tmp) / 'staged'
        staged.mkdir()
        app = staged / source.name
        subprocess.run(['/usr/bin/ditto', source, app], check=True)
        (app / EXECUTABLE).write_bytes(patched)
        subprocess.run(['/usr/bin/codesign', '--force', '--sign', '-', '--timestamp=none',
                        '--preserve-metadata=identifier,entitlements', '--generate-entitlement-der',
                        '--digest-algorithm=sha256', app], check=True)
        subprocess.run([*verify, app], check=True)
        (staged / 'MenuBarAgent.module').write_bytes(trust_module(app))
        staged.rename(output)
    print(f'Staged MenuBarAgent.app and MenuBarAgent.module in {output}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--system', required=True, type=Path, help='mounted 26C60 System volume root')
    parser.add_argument('--check', action='store_true', help='only check build, layout and instructions')
    args = parser.parse_args()
    try:
        prepare(args.system.resolve(), args.check)
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError) as error:
        parser.error(str(error))


if __name__ == '__main__':
    main()
