#!/usr/bin/env python3
"""SOC7 dual-band station integration with real crypto and bounded RX parsing."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from pearl_wifi_test_support import ROOT, station_test_sources
class StationTests(unittest.TestCase):
    def test_soc7_station_and_wpa2(self):
        with tempfile.TemporaryDirectory() as tmp:
            exe=Path(tmp)/'station'
            subprocess.run([os.environ.get('HOST_CC','cc'),'-std=c11','-Wall','-Wextra','-Werror',
                '-fsanitize=address,undefined','-DBR_LE_UNALIGNED=0','-DBR_BE_UNALIGNED=0','-g','-ffunction-sections','-fdata-sections','-Wl,--gc-sections',
                '-I'+str(ROOT/'application/include'),'-I'+str(ROOT/'build/tools/bearssl-source/inc'),
                '-I'+str(ROOT/'build/tools/bearssl-source/src'),str(ROOT/'build/tests/pearl_wifi_station_test.c'),
                *station_test_sources(),'-o',str(exe)],check=True)
            subprocess.run([str(exe)],check=True,timeout=20,env={**os.environ,'UBSAN_OPTIONS':'halt_on_error=1'})
if __name__=='__main__':unittest.main()
