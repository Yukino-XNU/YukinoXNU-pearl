#!/usr/bin/env python3
"""WFDMA0 vendor RXD ABI/length bounds, fault model and real N9 transfer."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
FIRMWARE = (ROOT / 'out/pearl/wifi-reference/android-device/firmware'
            / 'WIFI_RAM_CODE_soc7_0_1b_t_1.bin')


class WfdmaTests(unittest.TestCase):
    def test_vendor_rx_lengths_rings_command_dyn_window_and_faults(self):
        with tempfile.TemporaryDirectory() as tmp:
            p = Path(tmp)
            subprocess.run([
                os.environ.get('HOST_CC', 'cc'), '-std=c11', '-Wall', '-Wextra',
                '-Werror', '-Wno-unused-function', '-g',
                '-fsanitize=address,undefined',
                '-I' + str(ROOT / 'application/include'), '-I' + str(ROOT / 'build/tests'),
                str(ROOT / 'build/tests/pearl_wfdma_test.c'),
                str(ROOT / 'application/wifi/pearl_wfdma.c'),
                str(ROOT / 'application/wifi/firmware.c'),
                str(ROOT / 'application/wifi/nvram.c'),
                '-o', str(p / 'wfdma')], check=True)
            subprocess.run([str(p / 'wfdma'), str(FIRMWARE)], check=True,
                           timeout=int(os.environ.get('PEARL_HOST_TEST_TIMEOUT', '120')),
                           env={**os.environ, 'UBSAN_OPTIONS': 'halt_on_error=1'})


if __name__ == '__main__':
    unittest.main()
