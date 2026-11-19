"""Prove only the explicitly enabled native display TU can assemble SIMD."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest
ROOT = Path(__file__).resolve().parents[2]
WRAPPER = ROOT/'build/linux/target-cc.py'
PROBE = 'void probe(void){__asm__ volatile("movi v0.16b,#1":::"v0");}\n'
class Xr10CompileProfileTests(unittest.TestCase):
    def test_native_assembler_rejects_unapproved_simd(self):
        with tempfile.TemporaryDirectory(prefix='xr10-profile-', dir=ROOT/'out/pearl') as temporary:
            root = Path(temporary)
            directory = root/'libkern/yukino'
            directory.mkdir(parents=True)
            cases = [('blit.c', False, False), ('other.c', True, False), ('blit.c', True, True)]
            for name, opt, success in cases:
                source = directory/name
                source.write_text(PROBE)
                command = ['python3', '-B', str(WRAPPER), '-c', str(source), '-o', str(root/'test.o')]
                if opt: command += ['-DLK_XR10_NEON=1']
                result = subprocess.run(command, env={**os.environ, 'TMPDIR': temporary},
                                        capture_output=True, text=True, timeout=30)
                self.assertEqual(result.returncode == 0, success, result.stderr)
                if not success:
                    self.assertIn('instruction requires: neon', result.stderr)
    def test_production_converter_compiles_with_profile(self):
        with tempfile.TemporaryDirectory(prefix='xr10-production-', dir=ROOT/'out/pearl') as temporary:
            root = Path(temporary)
            source = root/'libkern/yukino/blit.c'
            source.parent.mkdir(parents=True)
            source.write_bytes((ROOT/'application/simplefb/blit.c').read_bytes())
            subprocess.run(['python3', '-B', str(WRAPPER), '-O2', '-mkernel', '-DLK_XR10_NEON=1',
                            '-I'+str(ROOT/'application/include'), '-c', str(source), '-o', str(root/'blit.o')],
                           env={**os.environ, 'TMPDIR': temporary}, capture_output=True, text=True,
                           check=True, timeout=30)
if __name__ == '__main__':
    unittest.main()
