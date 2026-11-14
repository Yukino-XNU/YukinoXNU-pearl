#!/usr/bin/env python3
"""Run the Pearl speaker stage (TFA9873 init, AFE DL1/I2S3 sequence and the
DL1 loop helpers) against host register models under ASan/UBSan."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


class AudioSpeakerTests(unittest.TestCase):
    def test_tfa9873_init_afe_sequence_and_loop(self):
        with tempfile.TemporaryDirectory() as directory:
            binary = Path(directory) / 'speaker'
            subprocess.run([os.environ.get('HOST_CC', 'cc'), '-std=c11', '-Wall',
                            '-Wextra', '-Werror', '-g',
                            '-fsanitize=address,undefined',
                            '-fno-sanitize-recover=undefined',
                            '-I' + str(ROOT / 'application/include'),
                            str(ROOT / 'application/audio/pearl_audio_probe.c'),
                            str(ROOT / 'application/gpio/mediatek.c'),
                            str(ROOT / 'build/tests/pearl_audio_speaker_test.c'),
                            '-o', str(binary)], check=True)
            result = subprocess.run([str(binary)], check=True, timeout=20,
                                    capture_output=True, text=True)
            self.assertIn('pearl_audio_speaker_test: ok', result.stdout)

    def test_xaga_reference_values_are_kept(self):
        """The AFE and TFA9873 values must stay the xaga port's (17e8bb0)."""
        source = (ROOT / 'application/audio/pearl_audio_probe.c').read_text()
        for pair in ('{0x000cU, 0x60000004U}', '{0x0040U, 0x00000a0bU}',
                     '{0x004cU, 0x0a313020U}', '{0x0310U, 0x10000139U}',
                     '{0x02U, 0x0628U}', '{0x70U, 0xa3fbU}',
                     '{0x20U, 0x2883U}', '{0x23U, 0x000bU}'):
            self.assertIn(pair, source)


if __name__ == '__main__':
    unittest.main()
