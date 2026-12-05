"""Check notification halves against the original 20H392 IOMFB decoder ABI."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


class VsyncAbiTests(unittest.TestCase):
    def test_real_vsync_payload_timestamps_and_counter(self):
        source = (ROOT / 'application/xnu/kernel_framebuffer.cpp').read_text()
        start = source.index('uint64_t values[6]', source.index('AppleCLCD::vsyncFired('))
        end = source.index('\n\t};', start) + len('\n\t};')
        declaration = source[start:end]
        # Original cache function at 0x1af22b850: pairs at +0x00 and +0x10
        # become refresh/presentation times; +0x20 becomes callback counter.
        model = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
static uint64_t pair(const uint64_t *message,unsigned byte_offset){
 const uint64_t *at=message+byte_offset/8;
 assert(at[0]<=UINT32_MAX&&at[1]<=UINT32_MAX);
 return at[0]|at[1]<<32;
}
static void send(uint64_t now,uint64_t count){
DECLARATION
 uint64_t refresh=pair(values,0),presented=pair(values,0x10),counter=pair(values,0x20);
 assert(refresh==now&&presented==now&&counter==count);
}
int main(void){
 send(0x0123456789abcdefULL,1);
 send(0x0123456789abcdefULL+1000,0x100000001ULL);
 send(0x100000000ULL,UINT64_MAX);
 puts("IOMFB VSync ABI: original 20H392 pair offsets, 64-bit times and counters PASS");
}
'''.replace('DECLARATION', declaration)
        with tempfile.TemporaryDirectory(prefix='pearl-vsync-abi-') as directory:
            path = Path(directory)
            (path / 'model.c').write_text(model)
            subprocess.run([os.environ.get('HOST_CC', 'cc'), '-std=c11', '-Wall', '-Wextra',
                            '-Werror', '-fsanitize=address,undefined',
                            str(path / 'model.c'), '-o', str(path / 'model')], check=True)
            subprocess.run([str(path / 'model')], check=True, timeout=15)


if __name__ == '__main__':
    unittest.main()
