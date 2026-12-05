#!/usr/bin/env python3
"""Verify live command-ring consumption and packet-buffer reuse."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT=Path(__file__).resolve().parents[2]

class LiveTxTests(unittest.TestCase):
    def test_ring_wrap_bounds_and_completion(self):
        with tempfile.TemporaryDirectory() as tmp:
            output=Path(tmp)/'live-tx'
            subprocess.run([os.environ.get('HOST_CC','cc'),'-std=c11','-Wall','-Wextra','-Werror',
                            '-fsanitize=address,undefined','-g','-I'+str(ROOT/'application/include'),
                            str(ROOT/'build/tests/pearl_wfdma_live_tx_test.c'),
                            str(ROOT/'application/wifi/nvram.c'),'-o',str(output)],check=True)
            subprocess.run([str(output)],check=True,timeout=10,
                           env={**os.environ,'UBSAN_OPTIONS':'halt_on_error=1'})

    def test_cut_through_payload_lifetime(self):
        with tempfile.TemporaryDirectory() as tmp:
            output=Path(tmp)/'data'
            subprocess.run([os.environ.get('HOST_CC','cc'),'-std=c11','-Wall','-Wextra','-Werror',
                            '-fsanitize=address,undefined','-g','-ffunction-sections','-fdata-sections',
                            '-Wl,--gc-sections','-I'+str(ROOT/'application/include'),
                            str(ROOT/'build/tests/pearl_wfdma_data_test.c'),'-o',str(output)],check=True)
            subprocess.run([str(output)],check=True,timeout=10,
                           env={**os.environ,'UBSAN_OPTIONS':'halt_on_error=1'})

if __name__=='__main__':unittest.main()
