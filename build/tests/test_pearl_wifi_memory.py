#!/usr/bin/env python3
"""Exercise per-boot CONN/WLAN reservation validation without hardware access."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest
ROOT=Path(__file__).resolve().parents[2]
class MemoryTests(unittest.TestCase):
    def test_current_fdt_addresses_and_lk_ownership(self):
        with tempfile.TemporaryDirectory() as d:
            binary=Path(d)/'memory'
            sources=['build/tests/pearl_wifi_memory_test.c','application/wifi/pearl_memory.c','application/fdt/fdt.c']
            subprocess.run([os.environ.get('HOST_CC','cc'),'-std=c11','-Wall','-Wextra','-Werror','-g','-fsanitize=address,undefined','-I'+str(ROOT/'application/include'),*[str(ROOT/f) for f in sources],'-o',str(binary)],check=True)
            subprocess.run([str(binary),str(ROOT/'out/pearl/inputs/live.dtb')],check=True,timeout=30)
if __name__=='__main__':unittest.main()
