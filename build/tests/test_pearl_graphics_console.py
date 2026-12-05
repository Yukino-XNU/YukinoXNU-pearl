"""Exercise the real framebuffer serial writer and submission diagnostic block."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


def function(source, name):
    at = source.index(name + '(')
    start = source.rfind('static ', 0, at)
    end = source.index('{', at) + 1
    depth = 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


def run_model(source):
    with tempfile.TemporaryDirectory(prefix='pearl-graphics-console-') as directory:
        path = Path(directory)
        (path / 'model.c').write_text(source)
        subprocess.run([os.environ.get('HOST_CC', 'cc'), '-std=c11', '-Wall', '-Wextra',
                        '-Werror', '-fsanitize=address,undefined', '-pthread',
                        str(path / 'model.c'), '-o', str(path / 'model')], check=True)
        subprocess.run([str(path / 'model')], check=True, timeout=20)


class GraphicsConsoleTests(unittest.TestCase):
    def test_fbcon_preserves_desktop_and_keeps_panic_text(self):
        source = (ROOT / 'devices/mediatek/xiaomi-pearl/xnu/source/pexpert/arm/pe_serial.c').read_text()
        methods = '\n'.join(function(source, name) for name in
                            ('fbcon_clear_row', 'fbcon_newline', 'fbcon_init', 'fbcon_transmit_data'))
        run_model(r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#define FBCON_SCALE 2
#define FBCON_FG 0xffffffffu
#define FBCON_BG 0xff000000u
static uint32_t pixels[32*64];
static volatile uint32_t *fbcon_base=pixels;
static uint32_t fbcon_width=32,fbcon_height=64,fbcon_stride=32*4;
static uint32_t fbcon_cols,fbcon_rows,fbcon_col,fbcon_row;
static int fbcon_quiet,graphics,panicking;
static const unsigned char iso_font[256*16]={0};
static int yukino_console_graphics_active(void){return graphics;}
static int panic_active(void){return panicking;}
METHODS
static void poison(void){for(unsigned i=0;i<32*64;i++)pixels[i]=0x12345678u;}
static void unchanged(void){for(unsigned i=0;i<32*64;i++)assert(pixels[i]==0x12345678u);}
int main(void){
 fbcon_init();poison();fbcon_transmit_data('A');assert(pixels[0]!=0x12345678u);
 graphics=1;poison();unsigned row=fbcon_row,col=fbcon_col;
 for(unsigned i=0;i<10000;i++)fbcon_transmit_data(i%3?'X':'\n');
 fbcon_init();unchanged();assert(fbcon_row==row&&fbcon_col==col);
 panicking=1;fbcon_transmit_data('P');assert(pixels[col*16]!=0x12345678u);
 graphics=0;panicking=0;poison();fbcon_init();assert(pixels[0]==FBCON_BG);
 fbcon_quiet=1;poison();fbcon_transmit_data('Q');unchanged();
 puts("Framebuffer serial writer: boot text, desktop ownership and panic text PASS");
 return 0;
}
'''.replace('METHODS', methods))

    def test_submit_diagnostics_have_a_shared_finite_budget(self):
        source = (ROOT / 'devices/mediatek/xiaomi-pearl/pearl_gpu/pearl.mali610.c').read_text()
        gate = function(source, 'mali_uapi_take_submit_log')
        start = source.index('if (mali_uapi_take_submit_log())')
        end = source.index('\n\tlck_mtx_lock(&gMaliApiLock);', start)
        block = source[start:end]
        run_model(r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <pthread.h>
static unsigned queries,logs,submits;
void pearl_mali610_host_bo_counts(uint32_t *a,uint32_t *b,uint32_t *c){
 __atomic_fetch_add(&queries,1,__ATOMIC_RELAXED);*a=1;*b=2;*c=3;
}
static int diagnostic_printf(const char *format,...){
 (void)format;__atomic_fetch_add(&logs,1,__ATOMIC_RELAXED);return 0;
}
GATE
static void submit_sample(void){
 uint32_t hw_group=1,queue_idx=0,stream_size=64,latest_flush=0;
 uint64_t stream_addr=0x10000;
#define printf diagnostic_printf
BLOCK
#undef printf
 __atomic_fetch_add(&submits,1,__ATOMIC_RELAXED);
}
static void *worker(void *unused){(void)unused;for(unsigned i=0;i<10000;i++)submit_sample();return NULL;}
int main(void){
 pthread_t threads[8];
 for(unsigned i=0;i<8;i++)assert(!pthread_create(&threads[i],NULL,worker,NULL));
 for(unsigned i=0;i<8;i++)assert(!pthread_join(threads[i],NULL));
 assert(submits==80000&&queries==16&&logs==16);
 for(unsigned i=0;i<10000;i++)assert(!mali_uapi_take_submit_log());
 puts("GPU submission diagnostics: 80000 concurrent submissions, 16 BO queries/logs PASS");
 return 0;
}
'''.replace('GATE', gate).replace('BLOCK', block))


if __name__ == '__main__':
    unittest.main()
