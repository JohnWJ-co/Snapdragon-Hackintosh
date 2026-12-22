#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Stage a compact-menu-bar SystemAppearance Assets.car for 26C60/26C62 (keeps the Dynamic Island).

SkyLight takes the menu bar height from the display shape Eraserhead_<subtype>. The island
shape (1986) has no notch part, so SkyLight falls back to a fixed ~92 physical pixels (45 pt
at 1472x920). With a notch part as well, SkyLight uses notch height + 1 pt and still
centres the CenterHUD in that bar. This script adds an island-sized notch group to the
1986 SVG and shrinks the island to 0.85 of its size, which gives a 35 pt bar and a 57x28 pt
active island (measured on a Yoga Slim 7x).

Reads the user's own System volume and writes only under build/. The target SVG must match
the pinned 26C60/26C62 original. The new block is written in place in a copy of the catalog and
the index length is updated. Nothing else changes and the file size stays the same. Needs
/usr/bin/compression_tool (macOS) or the lzfse CLI. See install.md §6.3.
"""
import argparse
import hashlib
import re
import shutil
import struct
import subprocess
import tempfile
from pathlib import Path

OUTPUT = Path(__file__).resolve().parents[2] / 'build/compact-menubar'
CATALOG = Path('System/Library/CoreServices/SystemAppearance.bundle/Contents/Resources/Assets.car')
# SHA-256 of the decompressed 26C60/26C62 Eraserhead_1986 vector rendition (Apple's K114-bezels SVG).
ORIGINAL_SVG = '45d4e796ce270210779885e7ad8ea55eb3f33b257f6e8134bb4793238b4d443b'
SUPPORTED_BUILDS = ('26C60', '26C62')
# Shape parameters, in SVG user units (1/72 inch). Measured result: 35 pt bar, island 57x28 pt.
DEFAULTS = dict(depth=21.2, width=30.0, radius=3.85, island_scale=0.85, island_bottom=19.4)

NUM = re.compile(r'[-+]?(?:\d+\.?\d*|\.\d+)(?:[eE][-+]?\d+)?')


# --- lzfse via the platform tool ------------------------------------------------------------

def _lzfse(data, encode):
    if Path('/usr/bin/compression_tool').exists():
        cmd = ['/usr/bin/compression_tool', '-encode' if encode else '-decode', '-a', 'lzfse']
    elif shutil.which('lzfse'):
        cmd = ['lzfse', '-encode' if encode else '-decode']
    else:
        raise ValueError('need /usr/bin/compression_tool (macOS) or the lzfse CLI')
    return subprocess.run(cmd, input=data, capture_output=True, check=True).stdout


def lzfse_decode(data):
    return _lzfse(data, False)


def lzfse_encode(data):
    return _lzfse(data, True)


# --- CSI / BOM ------------------------------------------------------------------------------

def svg_block_payload(block):
    """Return (rawd_offset, lzfse_payload) for an SVG CSI block, or None."""
    if len(block) < 0xC4 or block[:4] != b'ISTC' or block[0x18:0x1C] != b' GVS':
        return None
    rawd = 0xB8 + struct.unpack_from('<I', block, 0xA8)[0]
    if block[rawd:rawd + 4] != b'DWAR':
        return None
    length = struct.unpack_from('<I', block, rawd + 8)[0]
    if rawd + 12 + length != len(block) or struct.unpack_from('<I', block, 0xB4)[0] != 12 + length:
        raise ValueError('inconsistent SVG CSI lengths')
    return rawd, block[rawd + 12:]


def rebuild_block(block, payload):
    rawd, _ = svg_block_payload(block)
    if payload[:3] != b'bvx' or payload[-4:] != b'bvx$':
        raise ValueError('encoder did not produce a complete lzfse stream')
    new = bytearray(block[:rawd + 8]) + struct.pack('<I', len(payload)) + payload
    struct.pack_into('<I', new, 0xB4, 12 + len(payload))
    return bytes(new)


def bom_blocks(car):
    if car[:8] != b'BOMStore':
        raise ValueError('not a BOMStore asset catalog')
    index = struct.unpack_from('>I', car, 16)[0]
    for i in range(struct.unpack_from('>I', car, index)[0]):
        addr, length = struct.unpack_from('>II', car, index + 4 + 8 * i)
        if addr and length and addr + length <= len(car):
            yield i, index + 4 + 8 * i, addr, length


def find_svg(car, digest):
    """Blocks named Eraserhead.svg whose decoded SVG has the given SHA-256."""
    hits = []
    for i, entry, addr, length in bom_blocks(car):
        block = car[addr:addr + length]
        if b'Eraserhead.svg' not in block[0x28:0xA8]:
            continue
        parsed = svg_block_payload(block)
        if parsed and hashlib.sha256(lzfse_decode(parsed[1])).hexdigest() == digest:
            hits.append((i, entry, addr, length))
    return hits


# --- SVG geometry ---------------------------------------------------------------------------

def _fmt(v):
    t = f'{v:.3f}'.rstrip('0').rstrip('.')
    t = '0' if t in ('-0', '') else t
    return '.' + t[2:] if t.startswith('0.') else '-.' + t[3:] if t.startswith('-0.') else t


def _compact(vals):
    out = ''
    for v in vals:
        t = _fmt(v)
        if out and not t.startswith('-') and not (t.startswith('.') and '.' in re.split(r'[ -]', out)[-1]):
            out += ' '
        out += t
    return out


def transform_path(d, scale, cx, cy, dy):
    """Scale about (cx, cy), then shift by dy. Absolute coordinates are mapped, relative ones scaled."""
    out = []
    for seg in re.finditer(r'([MmLlHhVvCcSsQqTtZz])([^MmLlHhVvCcSsQqTtZzAa]*)', d):
        c, args = seg[1], [float(v) for v in NUM.findall(seg[2])]
        if c in 'Zz':
            out.append(c)
            continue
        new = []
        for i, v in enumerate(args):
            if c.islower():
                new.append(v * scale)
            elif c == 'H':
                new.append(cx + (v - cx) * scale)
            elif c == 'V':
                new.append(cy + (v - cy) * scale + dy)
            else:
                new.append(cx + (v - cx) * scale if i % 2 == 0 else cy + (v - cy) * scale + dy)
        out.append(c + _compact(new))
    return ''.join(out)


def _hline(svg, name):
    m = re.search(rf'id="{name}"[^>]*\sd="M({NUM.pattern})[ ,]({NUM.pattern})h({NUM.pattern})"', svg)
    if not m:
        raise ValueError(f'{name} not found')
    return float(m[1]), float(m[2]), float(m[3])


def eraserhead_group(cx, width, depth, r):
    """Seven named notch segments, laid out like the 14-inch notch shape (1964)."""
    left, right = cx - width / 2, cx + width / 2
    rb, k = min(2.2 * r, depth / 2, width / 4), 0.5523
    f = lambda v: f'{v:.4f}'.rstrip('0').rstrip('.')  # noqa: E731
    segs = [
        (f'M{f(left - r)} 0.0016C{f(left - r + k * r)} 0.0016 {f(left)} {f(r - k * r)} {f(left)} {f(r)}', 'eraserhead-topleft'),
        (f'M{f(left)} {f(r)}V{f(depth - rb)}', 'eraserhead-left'),
        (f'M{f(left)} {f(depth - rb)}C{f(left)} {f(depth - rb + k * rb)} {f(left + rb - k * rb)} {f(depth)} '
         f'{f(left + rb)} {f(depth)}', 'eraserhead-bottomleft'),
        (f'M{f(left + rb)} {f(depth)}H{f(right - rb)}', 'eraserhead-bottom'),
        (f'M{f(right - rb)} {f(depth)}C{f(right - rb + k * rb)} {f(depth)} {f(right)} {f(depth - rb + k * rb)} '
         f'{f(right)} {f(depth - rb)}', 'eraserhead-bottomright'),
        (f'M{f(right)} {f(depth - rb)}V{f(r)}', 'eraserhead-right'),
        (f'M{f(right)} {f(r)}C{f(right)} {f(r - k * r)} {f(right + r - k * r)} 0.0016 {f(right + r)} 0.0016', 'eraserhead-topright'),
    ]
    body = ''.join(f'        <path id="{pid}" class="cls-1" d="{d}"/>\n' for d, pid in segs)
    return f'      <g id="inner-bezel-eraserhead">\n{body}      </g>\n'


def hybrid_svg(svg, depth, width, radius, island_scale, island_bottom):
    if 'id="inner-bezel-eraserhead"' in svg or 'id="inner-bezel-island"' not in svg:
        raise ValueError('expected an island shape without a notch group')
    x0, top, dx = _hline(svg, 'island-outer-top')
    _, bottom, _ = _hline(svg, 'island-outer-bottom')
    cx, cy = x0 + dx / 2, (top + bottom) / 2
    dy = island_bottom - (cy + (bottom - cy) * island_scale)
    g0 = svg.index('<g id="inner-bezel-island">')
    g1 = svg.index('</g>', g0)
    group = re.sub(r'(\s)d="([^"]*)"',
                   lambda m: f'{m[1]}d="{transform_path(m[2], island_scale, cx, cy, dy)}"', svg[g0:g1])
    svg = svg[:g0] + group + svg[g1:]
    anchor = svg.index('\n', svg.index('<g id="inner-bezel">')) + 1
    return svg[:anchor] + eraserhead_group(cx, width, depth, radius) + svg[anchor:]


# --- main flow ------------------------------------------------------------------------------

def patch_catalog(car, shape):
    hits = find_svg(car, ORIGINAL_SVG)
    if len(hits) != 1:
        raise ValueError(f'expected exactly one original 26C60/26C62 Eraserhead_1986 SVG, found {len(hits)}'
                         ' (already patched, or a different build)')
    i, entry, addr, length = hits[0]
    old = car[addr:addr + length]
    svg = hybrid_svg(lzfse_decode(svg_block_payload(old)[1]).decode(), **shape).encode()
    new = rebuild_block(old, lzfse_encode(svg))
    if len(new) > len(old):
        raise ValueError(f'new block ({len(new)} B) does not fit in place of the old one ({len(old)} B)')
    out = bytearray(car)
    out[addr:addr + length] = new + bytes(length - len(new))
    struct.pack_into('>I', out, entry + 4, len(new))
    # Self-check: the new block decodes to the new SVG; nothing else in the file moved.
    if lzfse_decode(svg_block_payload(bytes(out[addr:addr + len(new)]))[1]) != svg:
        raise ValueError('round-trip check failed')
    outside = [p for p in range(len(car)) if car[p] != out[p] and not (addr <= p < addr + length or entry + 4 <= p < entry + 8)] \
        if len(car) < 64 << 20 else []
    if outside:
        raise ValueError('bytes outside the target block changed')
    return bytes(out), svg, (i, length, len(new))


def prepare(system, check_only, shape, output=OUTPUT):
    import plistlib
    build = plistlib.loads((system / 'System/Library/CoreServices/SystemVersion.plist').read_bytes())['ProductBuildVersion']
    if build not in SUPPORTED_BUILDS:
        raise ValueError(f'unsupported system build {build}, expected {" / ".join(SUPPORTED_BUILDS)}')
    src = system / CATALOG
    if src.resolve() != src.absolute():
        raise ValueError('Assets.car path must not contain symlinks')
    car = src.read_bytes()
    patched, svg, (index, old_len, new_len) = patch_catalog(car, shape)
    print(f'{build} Eraserhead_1986 original found (BOM block #{index}); new block {old_len} -> {new_len} B')
    if check_only:
        return
    if output.exists() or output.is_symlink():
        raise ValueError(f'move the previous output aside first: {output}')
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output.parent) as tmp:
        staged = Path(tmp) / 'staged'
        staged.mkdir()
        (staged / 'Assets.car').write_bytes(patched)
        (staged / 'Eraserhead_1986.svg').write_bytes(svg)
        (staged / 'SHA256SUMS').write_text(
            f'{hashlib.sha256(car).hexdigest()}  original/Assets.car\n'
            f'{hashlib.sha256(patched).hexdigest()}  Assets.car\n')
        staged.rename(output)
    print(f'Staged Assets.car in {output} (file size {len(patched)}, unchanged)')


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--system', required=True, type=Path, help='mounted 26C60/26C62 System volume root (or /)')
    parser.add_argument('--check', action='store_true', help='only check the build and the original SVG')
    for name, value in DEFAULTS.items():
        parser.add_argument('--' + name.replace('_', '-'), type=float, default=value, help=f'default {value}')
    args = parser.parse_args()
    shape = {k: getattr(args, k) for k in DEFAULTS}
    try:
        prepare(args.system.resolve(), args.check, shape)
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError) as error:
        parser.error(str(error))


if __name__ == '__main__':
    main()
