#!/usr/bin/env python3
"""Check CSF load-plan bounds before any firmware can reach a GPU allocator."""
import importlib.util
from pathlib import Path
import struct
import unittest

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location("csf", ROOT / "tools/pearl-csf-inspect.py")
csf = importlib.util.module_from_spec(spec)
spec.loader.exec_module(csf)


def fixture():
    data = bytearray(0x2000)
    struct.pack_into("<I", data, 0, csf.MAGIC)
    data[4] = 1
    struct.pack_into("<I", data, 16, 68)
    struct.pack_into("<6I", data, 20, 24 << 8, 13, 0, 4096, 0x100, 0x200)
    struct.pack_into("<6I", data, 44, 24 << 8, 0xC000001B,
                     0x4000000, 0x4001000, 0x1000, 0x1020)
    return data


class CsfTests(unittest.TestCase):
    def test_load_plan_has_independent_4k_pages_and_shared_interface(self):
        plan = csf.inspect(fixture())
        self.assertEqual(plan["nonprotected_bytes"], 8192)
        self.assertEqual(plan["sections"][0]["permissions"], "rx")
        self.assertEqual(plan["sections"][1]["cache_mode"], 3)
        self.assertFalse(plan["device_loaded"])

    def test_reject_corrupt_unbounded_and_unsupported_inputs(self):
        cases = [(0, 0), (16, 19), (16, 0x2004), (20, 0), (20, 25 << 8),
                 (20, 24 << 8 | 99), (24, 0x40), (28, 1), (32, 0),
                 (32, 0x2000000), (36, 0x20), (40, 0x2001), (40, 0x1800),
                 (48, 0x1B), (52, 0), (64, 0x1010)]
        for at, value in cases:
            with self.subTest(offset=at, value=value):
                data = fixture()
                struct.pack_into("<I", data, at, value)
                with self.assertRaises(ValueError):
                    csf.inspect(data)
        for length in (0, 3, 19, 20, 43, 67, 0x1010):
            with self.subTest(length=length), self.assertRaises(ValueError):
                csf.inspect(fixture()[:length])


if __name__ == "__main__":
    unittest.main()
