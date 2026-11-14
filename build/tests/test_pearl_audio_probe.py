#!/usr/bin/env python3
"""Run the actual TFA9874 identification probe against a host register model."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT=Path(__file__).resolve().parents[2]

class AudioProbeTests(unittest.TestCase):
    def test_actual_tfa9874_id_and_gpio_gate(self):
        with tempfile.TemporaryDirectory() as directory:
            binary=Path(directory)/'probe'
            subprocess.run([os.environ.get('HOST_CC','cc'),'-std=c11','-Wall',
                '-Wextra','-Werror','-g','-fsanitize=address,undefined',
                '-I'+str(ROOT/'application/include'),
                str(ROOT/'application/audio/pearl_audio_probe.c'),
                str(ROOT/'application/gpio/mediatek.c'),
                str(ROOT/'build/tests/pearl_audio_probe_test.c'),
                '-o',str(binary)],check=True)
            subprocess.run([str(binary)],check=True,timeout=20)

if __name__=='__main__':
    unittest.main()
