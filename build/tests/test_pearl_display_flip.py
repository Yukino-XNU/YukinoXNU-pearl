#!/usr/bin/env python3
"""Exercise the production nonblocking MT6895 scanout transaction."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


class DisplayFlipTests(unittest.TestCase):
    def test_eof_generations_and_recovery(self):
        with tempfile.TemporaryDirectory() as directory:
            binary = Path(directory) / 'scanout'
            subprocess.run([
                os.environ.get('HOST_CC', 'cc'), '-std=c11', '-Wall', '-Wextra',
                '-Werror', '-g', '-fsanitize=address,undefined',
                '-I' + str(ROOT / 'application/include'),
                str(ROOT / 'application/display/pearl_display_flip.c'),
                str(ROOT / 'build/tests/pearl_display_flip_test.c'),
                '-o', str(binary),
            ], check=True)
            subprocess.run([str(binary)], check=True, timeout=15)


if __name__ == '__main__':
    unittest.main()
