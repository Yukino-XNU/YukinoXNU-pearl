"""Run the pixel oracle used by the on-device Metal diagnostic."""
from pathlib import Path
import hashlib
import importlib.util
import json
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


class MetalProbeTests(unittest.TestCase):
    def test_runtime_overlay_is_repeatable_and_rejects_drift(self):
        spec = importlib.util.spec_from_file_location('pearl_metal_build', ROOT / 'build/pearl-metal.py')
        builder = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(builder)
        with tempfile.TemporaryDirectory() as directory:
            folder = Path(directory)
            target, receipt, patch = (folder / n for n in ('shadow.rs', 'receipt.json', 'fix.patch'))
            target.write_text('copy_pixels();\npaint_pixels();\n')
            receipt.write_text(json.dumps({'files': {'shadow.rs': hashlib.sha256(target.read_bytes()).hexdigest()}}))
            patch.write_text('--- a/shadow.rs\n+++ b/shadow.rs\n@@ -1,2 +1 @@\n copy_pixels();\n-paint_pixels();\n')
            builder.apply_runtime_patch(folder, receipt, patch, 'shadow.rs')
            self.assertEqual(target.read_text(), 'copy_pixels();\n')
            expected_receipt = receipt.read_bytes()
            builder.apply_runtime_patch(folder, receipt, patch, 'shadow.rs')
            self.assertEqual(receipt.read_bytes(), expected_receipt)
            patch.write_text(patch.read_text() + '\n')
            with self.assertRaises(AssertionError):
                builder.apply_runtime_patch(folder, receipt, patch, 'shadow.rs')
            self.assertEqual(target.read_text(), 'copy_pixels();\n')
            self.assertEqual(receipt.read_bytes(), expected_receipt)
            target.write_text('caller_edit();\n')
            with self.assertRaises(AssertionError):
                builder.apply_runtime_patch(folder, receipt, patch, 'shadow.rs')
            self.assertEqual(target.read_text(), 'caller_edit();\n')

    def test_failed_overlay_preserves_source_and_receipt(self):
        spec = importlib.util.spec_from_file_location('pearl_metal_build', ROOT / 'build/pearl-metal.py')
        builder = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(builder)
        with tempfile.TemporaryDirectory() as directory:
            folder = Path(directory)
            target, receipt, patch = (folder / n for n in ('shadow.rs', 'receipt.json', 'fix.patch'))
            target.write_text('different_source();\n')
            receipt.write_text(json.dumps({'files': {'shadow.rs': hashlib.sha256(target.read_bytes()).hexdigest()}}))
            before = receipt.read_bytes()
            patch.write_text('--- a/shadow.rs\n+++ b/shadow.rs\n@@ -1 +1 @@\n-old();\n+new();\n')
            with self.assertRaises(subprocess.CalledProcessError):
                builder.apply_runtime_patch(folder, receipt, patch, 'shadow.rs')
            self.assertEqual(target.read_text(), 'different_source();\n')
            self.assertEqual(receipt.read_bytes(), before)

    def test_colors_sentinels_padding_and_page_boundaries(self):
        source = r'''
#include <assert.h>
#include <stdlib.h>
#include "probe-check.h"
int main(void) {
 const size_t row=272, bytes=row*64;
 unsigned char *allocation=malloc(bytes+1);assert(allocation);
 unsigned char *p=allocation+1;
 memset(p,0xaa,bytes);
 for(size_t y=0;y<64;y++)for(size_t x=0;x<64;x++){
  uint32_t green=0xff00ff00;memcpy(p+y*row+x*4,&green,4);
 }
 struct PearlMetalProbeCheck c=pearl_metal_probe_check(p,bytes,row,64,64,0xff00ff00);
 assert(c.valid && !c.wrong && !c.poison && !c.zero);
 assert(c.first==0xff00ff00 && c.middle==0xff00ff00);
 c=pearl_metal_probe_check(p,bytes,row,64,64,0xffff0000);
 assert(c.valid && c.wrong==4096);
 for(size_t y=0;y<64;y++)for(size_t x=0;x<64;x++){
  uint32_t red=0xffff0000;memcpy(p+y*row+x*4,&red,4);
 }
 c=pearl_metal_probe_check(p,bytes,row,64,64,0xffff0000);
 assert(c.valid && !c.wrong);
 memset(p,0xaa,bytes);
 c=pearl_metal_probe_check(p,bytes,row,64,64,0xff00ff00);
 assert(c.valid && c.wrong==4096 && c.poison==4096 && !c.zero);
 memset(p,0,bytes);
 c=pearl_metal_probe_check(p,bytes,row,64,64,0xff00ff00);
 assert(c.valid && c.wrong==4096 && c.zero==4096 && !c.poison);
 assert(!pearl_metal_probe_check(p,bytes,255,64,64,0).valid);
 assert(!pearl_metal_probe_check(p,63*row+255,row,64,64,0).valid);
 assert(!pearl_metal_probe_check(p,bytes,row,SIZE_MAX,2,0).valid);
 assert(!pearl_metal_probe_check(p,SIZE_MAX,SIZE_MAX,1,SIZE_MAX,0).valid);
 assert(!pearl_metal_probe_check(NULL,bytes,row,64,64,0).valid);
 free(allocation);
 const size_t count=65536, capacity=count+256, offset=64;
 p=malloc(capacity);assert(p);memset(p,0xaa,capacity);memset(p+offset,0x5a,count);
 assert(!pearl_metal_probe_guard(p,capacity,offset,count));
 p[offset+4096]=0;p[offset+16384]=0;
 c=pearl_metal_probe_check(p+offset,count,count,count/4,1,0x5a5a5a5a);
 assert(c.valid && c.wrong==2);
 p[0]=0;p[capacity-1]=0;
 assert(pearl_metal_probe_guard(p,capacity,offset,count)==2);
 assert(pearl_metal_probe_guard(p,capacity,capacity,1)==SIZE_MAX);
 free(p);return 0;
}
'''
        with tempfile.TemporaryDirectory() as directory:
            folder = Path(directory)
            (folder / 'probe.c').write_text(source)
            subprocess.run(['cc', '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
                            '-fsanitize=address,undefined',
                            '-I' + str(ROOT / 'build/pearl-metal'),
                            str(folder / 'probe.c'), '-o', str(folder / 'probe')], check=True)
            subprocess.run([str(folder / 'probe')], check=True, timeout=5)


if __name__ == '__main__':
    unittest.main()
