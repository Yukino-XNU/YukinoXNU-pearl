#!/usr/bin/env python3
"""Exercise the actual raw log checkpoint without VFS/USB/controller access."""
from pathlib import Path
import os,subprocess,tempfile,unittest
ROOT=Path(__file__).resolve().parents[2]
class CheckpointTests(unittest.TestCase):
    def test_actual_raw_checkpoint_retry_and_concurrency(self):
        source=(ROOT/'devices/mediatek/xiaomi-pearl/xnu/source/bsd/dev/pearl_usb.c').read_text()
        a=source.index('/* Serialize periodic logging')
        b=source.index('static void\nusb_log_file_open',a)
        harness=(ROOT/'build/tests/pearl_wifi_checkpoint_test.c').read_text()
        harness=harness.replace('/* ACTUAL_RAW_CHECKPOINT */',source[a:b])
        with tempfile.TemporaryDirectory() as tmp:
            p=Path(tmp);(p/'checkpoint.c').write_text(harness)
            subprocess.run([os.environ.get('HOST_CC','cc'),'-std=c11','-Wall','-Wextra','-Werror',
                '-g','-pthread','-fsanitize=address,undefined',str(p/'checkpoint.c'),'-o',str(p/'checkpoint')],check=True)
            subprocess.run([str(p/'checkpoint')],check=True,timeout=30,
                           env={**os.environ,'UBSAN_OPTIONS':'halt_on_error=1'})
if __name__=='__main__':unittest.main()
