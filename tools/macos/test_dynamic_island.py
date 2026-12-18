# SPDX-License-Identifier: MIT
"""Host tests using synthetic Mach-O data and simulated macOS tools."""
import plistlib
import shutil
import struct
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

if __package__:
    from . import dynamic_island as island
else:
    import dynamic_island as island


def fixture():
    data = bytearray(16_057_024)
    struct.pack_into('>II', data, 0, 0xCAFEBABE, 2)
    for pos, subtype, start, end in [(8, 0x80000002, 0x4000, 0x800000), (28, 12, 0x800000, len(data))]:
        struct.pack_into('>5I', data, pos, 0x0100000C, subtype, start, end - start, 14)
        struct.pack_into('<4I', data, start, 0xFEEDFACF, 0x0100000C, subtype, 2)
    for offset, original, _ in island.PATCHES:
        struct.pack_into('<I', data, 0x4000 + offset, original)
    return data


def display(cmd, **kwargs):
    arch = cmd[cmd.index('--arch') + 1]
    digest = {'arm64e': 'aa', 'arm64e.x1': '11'}[arch] * 20
    return f'Hash type=sha256 size=32\nCDHash={digest}\nInfo.plist entries=26\n'


class DynamicIslandTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.output = self.root / 'build/dynamic-island'
        self.core = self.root / 'System/Library/CoreServices'
        self.app = self.core / 'MenuBarAgent.app'
        self.binary = self.app / island.EXECUTABLE
        self.binary.parent.mkdir(parents=True)
        (self.app / 'Contents/Info.plist').write_bytes(plistlib.dumps({}))
        (self.core / 'SystemVersion.plist').write_bytes(plistlib.dumps({'ProductBuildVersion': '26C60'}))

    def test_only_five_arm64e_words_change(self):
        original = fixture()
        result = island.patched_binary(original)
        for off, old, new in island.PATCHES:
            self.assertEqual(struct.unpack_from('<I', result, 0x4000 + off)[0], new)
            struct.pack_into('<I', result, 0x4000 + off, old)
        self.assertEqual(result, original)

    def test_refuse_mismatch_truncation_bad_slice_and_reapplication(self):
        data = fixture()
        with self.assertRaises(ValueError):
            island.patched_binary(island.patched_binary(data))
        with self.assertRaises(ValueError):
            island.patched_binary(data[:-1])
        for position in (12, 16, 0x4000, 0x4000 + 0x13A668):
            data[position] ^= 1
            with self.assertRaises(ValueError):
                island.patched_binary(data)
            data[position] ^= 1

    def test_preflight_and_wrong_build(self):
        self.binary.write_bytes(fixture())
        island.prepare(self.root, True, self.output)
        (self.core / 'SystemVersion.plist').write_bytes(plistlib.dumps({'ProductBuildVersion': '26C62'}))
        with self.assertRaisesRegex(ValueError, 'unsupported'):
            island.prepare(self.root, False, self.output)
        self.assertFalse(self.output.exists())

    @patch('subprocess.check_output', side_effect=display)
    @patch('subprocess.run')
    def test_stage_and_verify_module(self, run, _):
        def simulate(cmd, check):
            if cmd[0] == '/usr/bin/ditto':
                shutil.copytree(cmd[1], cmd[2])
            else:
                self.assertEqual(cmd[-1].name, 'MenuBarAgent.app')
                if '--sign' in cmd:
                    self.assertNotEqual(cmd[-1], self.app)
        run.side_effect = simulate
        data = fixture()
        self.binary.write_bytes(data)
        island.prepare(self.root, False, self.output)
        self.assertEqual(self.binary.read_bytes(), data)
        self.assertEqual((self.output / self.app.name / island.EXECUTABLE).read_bytes(), island.patched_binary(data))
        module = (self.output / 'MenuBarAgent.module').read_bytes()
        self.assertEqual(struct.unpack_from('<I16xI', module), (2, 2))
        self.assertEqual(module[24:], b'\x11' * 20 + b'\x02\0\0\0' + b'\xaa' * 20 + b'\x02\0\0\0')
        with self.assertRaisesRegex(ValueError, 'previous output'):
            island.prepare(self.root, False, self.output)

    @patch('subprocess.check_output')
    def test_reject_unbound_and_duplicate_signatures(self, info):
        info.return_value = display(['--arch', 'arm64e']).replace('entries=26', '=not bound')
        with self.assertRaisesRegex(ValueError, 'Info.plist'):
            island.trust_module(self.app)
        info.return_value = display(['--arch', 'arm64e'])
        with self.assertRaisesRegex(ValueError, 'distinct'):
            island.trust_module(self.app)

    @patch('subprocess.run')
    def test_signing_failure_leaves_no_output(self, run):
        self.binary.write_bytes(fixture())

        def simulate(cmd, check):
            if cmd[0] == '/usr/bin/ditto':
                shutil.copytree(cmd[1], cmd[2])
            elif '--sign' in cmd:
                raise subprocess.CalledProcessError(1, cmd)

        run.side_effect = simulate
        with self.assertRaises(subprocess.CalledProcessError):
            island.prepare(self.root, False, self.output)
        self.assertFalse(self.output.exists())
        self.assertEqual(self.binary.read_bytes(), fixture())


if __name__ == '__main__':
    unittest.main()
