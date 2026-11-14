#!/usr/bin/env python3
"""Check SCP ownership and mailbox addresses before any device register write."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


class SCPTests(unittest.TestCase):
    def test_current_fdt_memory_and_rv55_protocol(self):
        sources = ["build/tests/pearl_scp_test.c", "devices/mediatek/xiaomi-pearl/scp_protocol.c",
                   "devices/mediatek/xiaomi-pearl/memory_map.c", "application/memory/ranges.c",
                   "application/fdt/fdt.c"]
        with tempfile.TemporaryDirectory() as directory:
            binary = Path(directory) / "scp"
            subprocess.run([os.environ.get("HOST_CC", "cc"), "-std=c11", "-Wall", "-Wextra",
                            "-Werror", "-g", "-fsanitize=address,undefined",
                            "-I" + str(ROOT / "application/include"),
                            *[str(ROOT / s) for s in sources], "-o", str(binary)], check=True)
            subprocess.run([str(binary), str(ROOT / "out/pearl/inputs/live.dtb")],
                           check=True, timeout=30)


if __name__ == "__main__":
    unittest.main()
