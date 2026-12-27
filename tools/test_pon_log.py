#!/usr/bin/env python3
"""Checks tools/pon-log.py against rings built here, including one that wraps in the middle of a record."""
import importlib.util
import unittest
from pathlib import Path

spec = importlib.util.spec_from_file_location("pon_log", Path(__file__).with_name("pon-log.py"))
pon = importlib.util.module_from_spec(spec)
spec.loader.exec_module(pon)


def build(records, start=0):
    ring = bytearray(2 * pon.FIFO_BYTES)
    at = start
    for rec in records:
        for b in rec:
            ring[at % len(ring)] = b
            at += 1
    at %= len(ring)
    raw = bytearray(2 * pon.SDAM_BYTES + 16)
    raw[5], raw[6], raw[7] = 1, 0x4B + at % pon.FIFO_BYTES, at // pon.FIFO_BYTES
    for i in range(2):
        raw[i * pon.SDAM_BYTES + 11:(i + 1) * pon.SDAM_BYTES] = ring[i * pon.FIFO_BYTES:(i + 1) * pon.FIFO_BYTES]
    return bytes(raw)


class PonLogTests(unittest.TestCase):
    def test_order_across_blocks_and_wrap(self):
        recs = [bytes((1 + i % 7, 1 + i % 14, i, 255 - i)) for i in range(200)]
        for start in range(0, 234, 13):
            self.assertEqual(pon.entries(build(recs, start)), recs[-58:])

    def test_partly_filled(self):
        recs = [bytes((3, 6, 0, 0x84)), bytes((4, 7, 0, 7)), bytes((1, 1, 0, 0x85))]
        self.assertEqual(pon.entries(build(recs)), recs)

    def test_meaning(self):
        self.assertIn("PS_HOLD", pon.describe(6, 0, 0x84))
        self.assertIn("power key held", pon.describe(6, 0, 0x80))
        self.assertIn("hard reset", pon.describe(7, 0, 7))
        self.assertIn("undervoltage", pon.describe(9, 0, 0x40))
        self.assertIn("SID3", pon.describe(6, 0x31, 0xF5))
        self.assertNotIn("FAULT", pon.describe(9, 0, 0))

    def test_garbage_is_refused(self):
        with self.assertRaises(ValueError):
            pon.entries(bytes(272))


if __name__ == "__main__":
    unittest.main()
