#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host test for the firmware reader of make-wifi-addon.py with made-up firmware. Needs the zstd command."""
import importlib.util
import subprocess
import tempfile
import unittest
from pathlib import Path

SPEC = importlib.util.spec_from_file_location("make_wifi_addon", Path(__file__).with_name("make-wifi-addon.py"))
addon = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(addon)

DATA = bytes(range(200))


class ReadFirmware(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.dir = Path(tmp.name)
        self.raw = self.dir / "fw.bin"
        self.raw.write_bytes(DATA)

    def compress(self):
        subprocess.run(["zstd", "-q", "--rm", str(self.raw)], check=True)
        return self.dir / "fw.bin.zst"

    def test_raw(self):
        self.assertEqual(addon.read_firmware(self.dir, "fw.bin"), DATA)

    def test_zst(self):
        self.compress()
        self.assertEqual(addon.read_firmware(self.dir, "fw.bin"), DATA)

    def test_zst_symlink(self):
        zst = self.compress()
        zst.rename(self.dir / "real.zst")
        zst.symlink_to("real.zst")
        self.assertEqual(addon.read_firmware(self.dir, "fw.bin"), DATA)

    def test_missing(self):
        self.raw.unlink()
        with self.assertRaisesRegex(FileNotFoundError, "missing firmware"):
            addon.read_firmware(self.dir, "fw.bin")


if __name__ == "__main__":
    unittest.main()
