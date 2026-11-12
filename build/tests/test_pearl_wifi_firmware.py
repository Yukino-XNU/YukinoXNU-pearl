#!/usr/bin/env python3
"""Decode real device firmware/calibration; no physical memory access."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest
ROOT=Path(__file__).resolve().parents[2]
DEVICE=ROOT/'out/pearl/wifi-reference/android-device'
class FirmwareTests(unittest.TestCase):
    def test_real_device_images_and_bounded_emi_plan(self):
        with tempfile.TemporaryDirectory() as d:
            binary=Path(d)/'firmware'
            subprocess.run([os.environ.get('HOST_CC','cc'),'-std=c11','-Wall','-Wextra','-Werror','-g','-fsanitize=address,undefined','-I'+str(ROOT/'application/include'),*[str(ROOT/f) for f in ['build/tests/pearl_wifi_firmware_test.c','application/wifi/pearl_firmware.c','application/wifi/firmware.c','application/wifi/nvram.c']],'-o',str(binary)],check=True)
            subprocess.run([str(binary),str(DEVICE/'firmware/soc7_0_ram_wmmcu_1b_t_1_hdr.bin'),str(DEVICE/'firmware/WIFI_RAM_CODE_soc7_0_1b_t_1.bin'),str(DEVICE/'calibration/WIFI')],check=True,timeout=30)
if __name__=='__main__':unittest.main()
