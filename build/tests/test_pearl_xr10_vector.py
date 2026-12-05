"""Execute the native SIMD converter against semantic pixels and ABI guards."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest
ROOT = Path(__file__).resolve().parents[2]
class Xr10VectorTests(unittest.TestCase):
    @unittest.skipUnless(shutil.which('aarch64-linux-gnu-gcc') and shutil.which('qemu-aarch64'),
                         'AArch64 compiler and user-mode emulator required')
    def test_native_pixels_and_interrupted_abi(self):
        with tempfile.TemporaryDirectory(prefix='xr10-vector-', dir=ROOT/'out/pearl') as temporary:
            output = Path(temporary)/'test'
            environment = {**os.environ, 'TMPDIR': temporary}
            subprocess.run(['aarch64-linux-gnu-gcc', '-O2', '-mgeneral-regs-only', '-fno-tree-vectorize',
                            '-DLK_XR10_NEON=1', '-I'+str(ROOT/'application/include'),
                            str(ROOT/'build/tests/pearl_xr10_vector_test.c'),
                            str(ROOT/'application/simplefb/blit.c'), '-o', str(output)],
                           env=environment, check=True, timeout=30)
            result = subprocess.run(['qemu-aarch64', '-L', '/usr/aarch64-linux-gnu', str(output)],
                                    capture_output=True, text=True, check=True, timeout=30)
            self.assertIn('XR10 vector PASS', result.stdout)
            self.assertIn('BGRA vector PASS', result.stdout)
            self.assertIn('signal preemptions', result.stdout)
            print(result.stdout.strip())
if __name__ == '__main__':
    unittest.main()
