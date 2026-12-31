#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host test for gpu_fw_blobs.py with made-up firmware. Needs the zstd command."""
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest import mock

import gpu_fw_blobs as fw


class GpuFirmware(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.paths = []
        for i, (_, name) in enumerate(fw.FIRMWARE):
            path = self.root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(bytes((i + j) & 0xFF for j in range(40 + i)))
            self.paths.append(path)

    def compress(self, path):
        subprocess.run(["zstd", "-q", "--rm", str(path)], check=True)

    def test_sizes_and_bytes(self):
        text = fw.render(self.root)
        for i, (symbol, _) in enumerate(fw.FIRMWARE):
            self.assertIn(f"{symbol}_size = {40 + i}u;", text)
        self.assertIn("  0x00,0x01,0x02,", text)

    def test_zst_gives_the_same_output(self):
        plain = fw.render(self.root)
        for path in self.paths:
            self.compress(path)
        self.assertFalse(any(path.exists() for path in self.paths))
        self.assertEqual(fw.render(self.root), plain)

    def test_zst_symlink_gives_the_same_output(self):
        plain = fw.render(self.root)
        for path in self.paths:
            self.compress(path)
            zst = path.with_name(path.name + ".zst")
            real = zst.with_name("real-" + zst.name)
            zst.rename(real)
            zst.symlink_to(real.name)
        self.assertEqual(fw.render(self.root), plain)

    def test_each_missing_file_stops(self):
        for path in self.paths:
            data = path.read_bytes()
            path.unlink()
            with self.subTest(path.name), self.assertRaisesRegex(fw.FirmwareError, "missing GPU firmware"):
                fw.render(self.root)
            path.write_bytes(data)

    def test_empty_file_stops(self):
        self.paths[1].write_bytes(b"")
        with self.assertRaisesRegex(fw.FirmwareError, "empty"):
            fw.render(self.root)

    def test_damaged_zst_stops(self):
        self.compress(self.paths[2])
        zst = self.paths[2].with_name(self.paths[2].name + ".zst")
        zst.write_bytes(zst.read_bytes()[:-4])
        with self.assertRaisesRegex(fw.FirmwareError, "cannot decompress"):
            fw.render(self.root)

    def test_no_zstd_command(self):
        self.compress(self.paths[0])
        with mock.patch.object(fw.subprocess, "run", side_effect=FileNotFoundError):
            with self.assertRaisesRegex(fw.FirmwareError, "needs the zstd command"):
                fw.render(self.root)

    def test_stale_empty_output_is_replaced(self):
        """The old script kept an earlier output, so blobs of size 0 survived installing the firmware."""
        out = self.root / "blobs.c"
        out.write_text("const uint32_t x1e_gmu_fw_size = 0u;\n")
        with mock.patch.object(fw, "Path", side_effect=lambda p: self.root if p == "/lib/firmware" else Path(p)):
            with mock.patch.object(fw.sys, "argv", ["gpu_fw_blobs.py", str(out)]):
                self.assertEqual(fw.main(), 0)
        self.assertIn("x1e_gmu_fw_size = 40u;", out.read_text())


if __name__ == "__main__":
    unittest.main()
