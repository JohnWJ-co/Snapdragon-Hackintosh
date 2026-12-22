# SPDX-License-Identifier: MIT
"""Host tests using a synthetic BOM catalog and SVG; lzfse is simulated with zlib."""
import hashlib
import plistlib
import re
import struct
import tempfile
import unittest
import zlib
from pathlib import Path
from unittest.mock import patch

if __package__:
    from . import compact_menubar as cm
else:
    import compact_menubar as cm

SVG = '''<?xml version="1.0" encoding="UTF-8"?>
<svg id="test-bezels" xmlns="http://www.w3.org/2000/svg" viewBox="0 0 855 561">
  <g id="inner-bezel">
      <g id="inner-bezel-island">
        <path id="island-outer-bottom" class="cls-1" d="M431.2773,22.6203h-7.5"/>
        <path id="island-outer-right" class="cls-1" d="M431.2773,4.5243c9.05,0,9.05,18.096,0,18.096"/>
        <path id="island-outer-top" class="cls-1" d="M423.7773,4.5243h7.5"/>
        <path id="island-outer-left" class="cls-1" d="M423.7773,22.6203c-9.05,0-9.05-18.096,0-18.096"/>
      </g>
      <path id="inner-bezel-top" class="cls-1" d="M32.5,0h790"/>
  </g>
''' + ' ' * 3000 + '''</svg>
'''


def fake_encode(data, level=9):
    return b'bvx-' + zlib.compress(data, level) + b'bvx$'


def fake_decode(data):
    return zlib.decompress(data[4:-4])


def csi(payload, name=b'Eraserhead.svg'):
    head = bytearray(0xB8)
    head[0:4] = b'ISTC'
    head[0x18:0x1C] = b' GVS'
    head[0x28:0x28 + len(name)] = name
    struct.pack_into('<III', head, 0xA8, 0x1C, 1, 0)
    struct.pack_into('<I', head, 0xB4, 12 + len(payload))
    return bytes(head) + bytes(0x1C) + b'DWAR' + struct.pack('<II', 1, len(payload)) + payload


def catalog(blocks):
    """Minimal BOMStore: 32-byte header, blocks, then the index."""
    body, addrs = bytearray(b'BOMStore' + bytes(24)), []
    for b in blocks:
        addrs.append((len(body), len(b)))
        body += b
    index = len(body)
    body += struct.pack('>I', len(addrs) + 1) + struct.pack('>II', 0, 0)
    for a, n in addrs:
        body += struct.pack('>II', a, n)
    struct.pack_into('>II', body, 16, index, len(body) - index)
    return bytes(body)


class CompactMenubarTests(unittest.TestCase):
    def setUp(self):
        for name, fn in (('lzfse_encode', fake_encode), ('lzfse_decode', fake_decode)):
            p = patch.object(cm, name, side_effect=fn)
            p.start()
            self.addCleanup(p.stop)
        p = patch.object(cm, 'ORIGINAL_SVG', hashlib.sha256(SVG.encode()).hexdigest())
        p.start()
        self.addCleanup(p.stop)
        # The original is stored uncompressed (level 0) so the rebuilt block fits in place.
        self.target = csi(fake_encode(SVG.encode(), 0))
        self.car = catalog([b'x' * 100, csi(fake_encode(b'<svg id="other"/>', 0)), self.target, b'y' * 50])

    def test_only_target_block_and_its_length_change(self):
        out, svg, (_, old_len, new_len) = cm.patch_catalog(self.car, cm.DEFAULTS)
        self.assertEqual(len(out), len(self.car))
        self.assertLess(new_len, old_len)
        addr = self.car.index(self.target)
        changed = [i for i in range(len(out)) if out[i] != self.car[i]]
        index = struct.unpack_from('>I', self.car, 16)[0]
        entry = index + 4 + 8 * 3 + 4  # length field of block #3
        self.assertTrue(all(addr <= i < addr + old_len or entry <= i < entry + 4 for i in changed))
        text = svg.decode()
        self.assertIn('id="inner-bezel-eraserhead"', text)
        self.assertEqual(len(re.findall(r'id="eraserhead-', text)), 7)
        self.assertEqual(cm._hline(text, 'island-outer-bottom')[1], 19.4)

    def test_rejects_other_builds_and_double_patching(self):
        out, _, _ = cm.patch_catalog(self.car, cm.DEFAULTS)
        with self.assertRaisesRegex(ValueError, 'found 0'):
            cm.patch_catalog(out, cm.DEFAULTS)
        with patch.object(cm, 'ORIGINAL_SVG', '0' * 64), self.assertRaisesRegex(ValueError, 'found 0'):
            cm.patch_catalog(self.car, cm.DEFAULTS)

    def test_rejects_block_that_does_not_fit(self):
        car = catalog([csi(fake_encode(SVG.encode(), 9))])
        with patch.object(cm, 'lzfse_encode', side_effect=lambda d: fake_encode(d, 0)), \
                self.assertRaisesRegex(ValueError, 'does not fit'):
            cm.patch_catalog(car, cm.DEFAULTS)

    def test_identity_transform_keeps_coordinates(self):
        d = 'M431.2773,4.5243c1.176,0,2.533-.012,3.642.081s-.415,2.81-1.172,3.983H10V5'
        nums = lambda s: [float(v) for v in cm.NUM.findall(s)]  # noqa: E731
        for a, b in zip(nums(d), nums(cm.transform_path(d, 1.0, 427.5, 13.6, 0.0))):
            self.assertAlmostEqual(a, b, places=3)

    def test_prepare_writes_only_build_output(self):
        for build in ('26C60', '26C62'):
            with self.subTest(build=build), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp).resolve()
                core = root / 'System/Library/CoreServices'
                (root / cm.CATALOG).parent.mkdir(parents=True)
                (root / cm.CATALOG).write_bytes(self.car)
                (core / 'SystemVersion.plist').write_bytes(plistlib.dumps({'ProductBuildVersion': build}))
                output = root / 'build/compact-menubar'
                cm.prepare(root, True, cm.DEFAULTS, output)
                self.assertFalse(output.exists())
                cm.prepare(root, False, cm.DEFAULTS, output)
                self.assertEqual((root / cm.CATALOG).read_bytes(), self.car)
                self.assertEqual(sorted(p.name for p in output.iterdir()), ['Assets.car', 'Eraserhead_1986.svg', 'SHA256SUMS'])
                with self.assertRaisesRegex(ValueError, 'move the previous output'):
                    cm.prepare(root, False, cm.DEFAULTS, output)
                (core / 'SystemVersion.plist').write_bytes(plistlib.dumps({'ProductBuildVersion': '26D1'}))
                with self.assertRaisesRegex(ValueError, 'unsupported system build'):
                    cm.prepare(root, True, cm.DEFAULTS, output)


if __name__ == '__main__':
    unittest.main()
