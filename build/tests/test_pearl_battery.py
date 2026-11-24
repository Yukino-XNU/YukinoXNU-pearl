#!/usr/bin/env python3
import os,re,subprocess,tempfile,unittest
from pathlib import Path
ROOT=Path(__file__).resolve().parents[2]
class BatteryTests(unittest.TestCase):
    def test_owned_gic_spi_mask(self):
        src=(ROOT/'application/xnu/kernel_irq.c').read_text()
        src=src[src.index('int yukino_gic_mask_spi('):src.index('static void selftest_timer(')]
        model=r'''
#include <assert.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <lk/memory_map.h>
static uint32_t registers[0x10000/4],original[0x10000/4];
static struct lk_memory_range distributor;
static unsigned reject,busy;
static void hardware(void){
    assert(registers[0x194/4]==(1U<<23));
    if(!reject)registers[0x114/4]&=~registers[0x194/4];
    if(busy)registers[0]|=0x80000000U;
}
#define __atomic_thread_fence(order) hardware()
ACTUAL_SOURCE
static void reset(void){
    memset(registers,0,sizeof(registers));registers[0]=0x12;
    registers[0x114/4]=0xffffffffU;registers[0x110/4]=0xfeedbeef;
    memcpy(original,registers,sizeof(registers));
    distributor=(struct lk_memory_range){(uintptr_t)registers,sizeof(registers)};reject=busy=0;
}
int main(void){
    reset();assert(!yukino_gic_mask_unhandled_spi(183));
    assert(registers[0x114/4]==(0xffffffffU&~(1U<<23)));
    reset();assert(yukino_gic_mask_unhandled_spi(27));assert(!memcmp(registers,original,sizeof(registers)));
    reset();reject=1;assert(yukino_gic_mask_unhandled_spi(183));
    reset();assert(!yukino_gic_mask_spi(183));assert(registers[0x114/4]==(0xffffffffU&~(1U<<23)));
    for(unsigned i=0;i<sizeof(registers)/4;++i)if(i!=0x114/4&&i!=0x194/4)assert(registers[i]==original[i]);
    reset();reject=1;assert(yukino_gic_mask_spi(183));
    reset();busy=1;assert(yukino_gic_mask_spi(183));
    reset();assert(yukino_gic_mask_spi(31)&&yukino_gic_mask_spi(1020)&&!memcmp(registers,original,sizeof(registers)));
    reset();distributor.base=0;assert(yukino_gic_mask_spi(183));
    reset();distributor.size=0x100;assert(yukino_gic_mask_spi(183)&&!memcmp(registers,original,sizeof(registers)));
    puts("PASS: actual GIC SPI183 W1C mask, unrelated enables/routing preserved, rejected unacknowledged mask/RWP timeout/invalid resources");
}
'''.replace('ACTUAL_SOURCE',src)
        with tempfile.TemporaryDirectory() as tmp:
            p=Path(tmp);(p/'gic.c').write_text(model)
            subprocess.run([os.environ.get('HOST_CC','cc'),'-std=c11','-Wall','-Wextra','-Werror',
                '-g','-fsanitize=address,undefined','-I'+str(ROOT/'application/include'),
                str(p/'gic.c'),'-o',str(p/'gic')],check=True)
            subprocess.run([str(p/'gic')],check=True,timeout=20)
    def test_actual_fdt_lk_native_power_handoff(self):
        with tempfile.TemporaryDirectory() as tmp:
            p=Path(tmp)
            for name in ['libkern/libkern.h','pexpert/device_tree.h']:
                h=p/name;h.parent.mkdir(parents=True,exist_ok=True);h.write_text('/* harness declarations */\n')
            subprocess.run([os.environ.get('HOST_CC','cc'),'-std=c11','-Wall','-Wextra','-Werror',
                '-Wno-misleading-indentation','-g','-fsanitize=address,undefined',
                '-I'+str(p),'-I'+str(ROOT/'application/include'),
                '-I'+str(ROOT/'platform/mediatek/MT6895/include'),
                *[str(ROOT/f) for f in ['build/tests/pearl_power_handoff_test.c',
                    'devices/mediatek/xiaomi-pearl/power.c','platform/mediatek/MT6895/watchdog.c',
                    'application/xnu/adt.c','application/fdt/fdt.c','application/fdt/resources.c',
                    'application/power/bq28z610.c','application/power/mt6375.c']],'-o',str(p/'handoff')],check=True)
            subprocess.run([str(p/'handoff'),str(ROOT/'out/pearl/inputs/live.dtb')],check=True,timeout=20)
    def test_protocol_and_readonly_charger(self):
        with tempfile.TemporaryDirectory() as tmp:
            out=Path(tmp)/'power'
            subprocess.run([os.environ.get('HOST_CC','cc'),'-std=c11','-Wall','-Wextra','-Werror','-g',
                '-fsanitize=address,undefined','-I'+str(ROOT/'application/include'),
                *[str(ROOT/p) for p in ['build/tests/power_test.c','application/power/bq28z610.c',
                    'application/power/mt6375.c','application/i2c/mediatek.c']],'-o',str(out)],check=True)
            subprocess.run([str(out)],check=True,timeout=20)
    def test_actual_service_retry_and_charging(self):
        with tempfile.TemporaryDirectory() as tmp:
            p=Path(tmp)
            for name in ['IOKit/pwr_mgt/IOPMPowerSource.h','IOKit/IOWorkLoop.h',
                'IOKit/IOTimerEventSource.h','IOKit/IOLib.h','libkern/c++/OSNumber.h',
                'pexpert/pexpert.h','pexpert/device_tree.h']:
                h=p/name;h.parent.mkdir(parents=True,exist_ok=True);h.write_text('#include "battery_iokit_stubs.h"\n')
            subprocess.run([os.environ.get('HOST_CXX','c++'),'-std=c++17','-Wall','-Wextra','-Werror',
                '-Wno-misleading-indentation','-g','-fsanitize=address,undefined',
                '-I'+str(p),'-I'+str(ROOT/'build/tests'),'-I'+str(ROOT/'application/include'),
                str(ROOT/'build/tests/pearl_battery_service_test.cpp'),'-o',str(p/'service')],check=True)
            subprocess.run([str(p/'service')],check=True,timeout=20)
    def test_native_clock_owner_and_lcd_preservation(self):
        with tempfile.TemporaryDirectory() as tmp:
            p=Path(tmp)
            for name in ['IOKit/IOLocks.h','libkern/libkern.h']:
                h=p/name;h.parent.mkdir(parents=True,exist_ok=True);h.write_text('/* harness declarations */\n')
            src=(ROOT/'platform/mediatek/MT6895/kernel_i2c.c').read_text()
            # Hardware counter is the only architecture substitution. Model
            # barriers apply the real SET/CLR MMIO command to a checking gate.
            src=re.sub(r'static lk_u64 usec\(void \*context\)\s*\{.*?\n\}',
                'static lk_u64 usec(void *context){(void)context;return 1;}',src,flags=re.S)
            src=re.sub(r'__asm__ volatile\([^;]*\);','model_barrier();',src)
            (p/'native_i2c_under_test.h').write_text(src)
            subprocess.run([os.environ.get('HOST_CC','cc'),'-std=c11','-Wall','-Wextra','-Werror',
                '-Wno-misleading-indentation','-g','-fsanitize=address,undefined',
                '-I'+str(p),'-I'+str(ROOT/'application/include'),
                str(ROOT/'build/tests/pearl_i2c_clock_test.c'),'-o',str(p/'clock')],check=True)
            subprocess.run([str(p/'clock')],check=True,timeout=20)
if __name__=='__main__':unittest.main()
