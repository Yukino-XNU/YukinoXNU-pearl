"""Exercise configured-PLL decoding and the actual read-only observer."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT=Path(__file__).resolve().parents[2]

class ClockTests(unittest.TestCase):
    def compile_run(self,source):
        directory=ROOT/'out/tests/pearl-clock'
        directory.mkdir(parents=True,exist_ok=True)
        with tempfile.TemporaryDirectory(dir=directory) as temporary:
            p=Path(temporary);(p/'clock.c').write_text(source)
            subprocess.run([os.environ.get('HOST_CC','cc'),'-std=c11','-Wall','-Wextra','-Werror',
                            '-fsanitize=address,undefined','-I'+str(ROOT/'application/include'),
                            str(p/'clock.c'),'-o',str(p/'clock')],check=True)
            subprocess.run([str(p/'clock')],check=True,timeout=15)

    def test_pll_decode_against_android_frequency_points(self):
        self.compile_run(r'''
#include <assert.h>
#include <stdint.h>
#include <lk/pearl_clock.h>
int main(void){
 unsigned rates[]={125000,243000,350000,385000,430000,487000,610000,950000};
 for(unsigned n=0;n<sizeof(rates)/sizeof(rates[0]);++n)
 for(unsigned shift=1;shift<=4;++shift){
  uint64_t pcw=(((uint64_t)rates[n]<<(14+shift))+13000)/26000;
  if(pcw>0x3fffff)continue;
  uint32_t raw=(uint32_t)pcw|(shift<<24)|0x80000000U;
  unsigned rate=pearl_clock_pll_khz(raw);
  assert(rate+1>=rates[n]&&rate<=rates[n]+1);
 }
 assert(!pearl_clock_pll_khz(0));assert(!pearl_clock_pll_khz(UINT32_MAX));
 assert(!pearl_clock_pll_khz(1));assert(!pearl_clock_pll_khz(0x3fffff));
 /* Reads remain inside the two DT-advertised 0x400-byte windows. */
 assert(PEARL_CLOCK_GPU_CON1+4<=0x400);
 assert(PEARL_CLOCK_STACK_CON0>=0xc00&&PEARL_CLOCK_STACK_CON1+4<=0x1000);
 assert(PEARL_CLOCK_DVFSRC_CURRENT==0x5f0);
}
''')

    def test_observer_power_lifetime_throttle_and_failed_mapping(self):
        text=(ROOT/'devices/mediatek/xiaomi-pearl/xnu_gpueb.c').read_text()
        struct=text[text.index('struct eb_probe {'):text.index('\n};',text.index('struct eb_probe {'))+3]
        body=text[text.index('static void observe_clocks('):text.index('static void csf_pause(')]
        model=r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stddef.h>
#include <lk/pearl_clock.h>
typedef uintptr_t vm_offset_t;
#define NSEC_PER_MSEC 1
STRUCT
static unsigned checks,reads,maps,logs,lost_at,failed_map;
static int powered=1;static uint64_t now;
static void barrier(void){}
static int gpu_powered(struct eb_probe *p){(void)p;++checks;return powered&&(!lost_at||checks<lost_at);}
static uint64_t mach_absolute_time(void){return now;}
static void clock_interval_to_deadline(unsigned n,unsigned units,uint64_t *out){assert(n==2000&&units==1);*out=now+n;}
static vm_offset_t ml_io_map(vm_offset_t p,size_t n){
 ++maps;assert(n==4096);assert(p==PEARL_CLOCK_PLL_BASE||p==PEARL_CLOCK_DVFSRC_BASE);
 if(failed_map&&p==PEARL_CLOCK_PLL_BASE)return 0;
 return p;
}
static uint32_t rd(vm_offset_t p,unsigned offset){
 ++reads;
 if(p==PEARL_CLOCK_PLL_BASE){
  assert(offset==0||offset==12||offset==0xc00||offset==0xc0c);
  if(offset==12)return 0x82000000U|2394585U;
  if(offset==0xc0c)return 0x83000000U|1764431U;
  return 1;
 }
 if(p==PEARL_CLOCK_DVFSRC_BASE){assert(offset==0x5f0);return 26;}
 assert(p==0x10000000UL&&(offset==0x50||offset==0x60));return 0;
}
static int log_line(const char *format,...){(void)format;++logs;return 0;}
#define printf log_line
ACTUAL
#undef printf
static void reset(void){checks=reads=maps=logs=lost_at=failed_map=0;powered=1;now=0;}
int main(void){
 struct eb_probe p={0};reset();assert(csf_powered(&p));assert(checks==1&&!maps&&!reads);
 reset();p.clock_trace=1;powered=0;assert(!csf_powered(&p));assert(!maps&&!reads);
 reset();p.uncertain=1;observe_clocks(&p);assert(!maps&&!reads);
 assert(!p.clock_busy);
 p.clock_busy=1;observe_clocks(&p);assert(!maps&&!reads);p.clock_busy=0;
 reset();p.uncertain=0;p.clock_top=0x10000000UL;observe_clocks(&p);
 assert(maps==2&&reads==7&&logs==1&&p.clock_samples==1&&p.clock_next==2000);
 assert(!p.clock_busy);
 unsigned before=reads;now=1999;observe_clocks(&p);assert(reads==before&&logs==1);
 now=2000;observe_clocks(&p);assert(maps==2&&logs==2);
 p.clock_samples=256;now=4000;observe_clocks(&p);assert(logs==2);
 reset();p=(struct eb_probe){.clock_trace=1};failed_map=1;observe_clocks(&p);
 assert(maps==2&&!reads&&!logs);failed_map=0;now=2000;observe_clocks(&p);assert(maps==3&&logs==1);
 for(unsigned drop=2;drop<=4;++drop){
  reset();p=(struct eb_probe){.clock_trace=1};lost_at=drop;observe_clocks(&p);assert(!logs);
  assert(!p.clock_busy);
  if(drop==2)assert(!reads);
  if(drop==3)assert(reads==2);
 }
 puts("PLL observer: decode, power gates, bounded maps/reads and sampling PASS");
}
'''
        self.compile_run(model.replace('STRUCT',struct).replace('ACTUAL',body))

if __name__=='__main__':unittest.main()
