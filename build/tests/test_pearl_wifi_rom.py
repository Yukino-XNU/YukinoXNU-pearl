#!/usr/bin/env python3
"""Execute SOC7 ROM startup and native temporary-map cleanup under faults."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from test_pearl_wifi_power import ROOT

class RomTests(unittest.TestCase):
    def test_rom_and_native_adapter(self):
        with tempfile.TemporaryDirectory() as tmp:
            p=Path(tmp)
            for name in ['libkern/libkern.h','vm/memory_types.h']:
                h=p/name;h.parent.mkdir(parents=True,exist_ok=True)
                h.write_text('#define VM_WIMG_IO 7\n')
            pexpert=p/'pexpert/pexpert.h'
            pexpert.parent.mkdir()
            pexpert.write_text('static inline int PE_parse_boot_argn(const char *key, void *value, int size) {\n'
                               '    (void)key; (void)value; (void)size; return 0;\n}\n')
            for adapter in [False,True]:
                with self.subTest(adapter=adapter):
                    subprocess.run([os.environ.get('HOST_CC','cc'),'-std=c11','-Wall','-Wextra',
                        '-Werror','-Wno-unused-function','-Wno-misleading-indentation','-g',
                        '-fsanitize=address,undefined','-I'+str(p),'-I'+str(ROOT),
                        '-I'+str(ROOT/'application/include'),
                        *(['-DNATIVE_ADAPTER'] if adapter else []),
                        str(ROOT/'build/tests/pearl_wifi_rom_test.c'),
                        str(ROOT/'application/wifi/pearl_rom.c'),str(ROOT/'application/wifi/pearl_hif.c'),'-o',str(p/'rom')],check=True)
                    subprocess.run([str(p/'rom')],check=True,timeout=int(os.environ.get('PEARL_HOST_TEST_TIMEOUT','60')),
                        env={**os.environ,'UBSAN_OPTIONS':'halt_on_error=1'})

    def test_power_mode6_cleanup_and_stage_gate(self):
        from test_pearl_wifi_wfsys import harness
        source=(ROOT/'devices/mediatek/xiaomi-pearl/xnu_wifi_power.c').read_text()
        source='\n'.join(l for l in source.splitlines() if not l.startswith('#include'))
        source=source.replace('return *(volatile uint32_t *)(base+off);','return checked_read(base,off);')
        source=source.replace('uint32_t value=*(volatile uint32_t *)(base+off);','uint32_t value=checked_read(base,off);')
        h=harness(source).replace('*(int *)v=4;','*(int *)v=6;')
        h=h.replace('W3 result=1; CONN off/protected','W5 result=1; CONN off/protected')
        h=h.replace('W3 result=0; CONN off/protected','W5 result=0; CONN off/protected')
        h=h.replace('assert(ready(arg));return 1;',
            'assert(ready(arg)&&stage_calls==1);return is("rom_retained")?-1:is("rom_timeout")?0:1;')
        h=h.replace('if(success){', 'if(is("rom_retained")){assert(!off&&!wf_off&&!strstr(text,"W1 restored"));return 0;}\n    if(success){')
        with tempfile.TemporaryDirectory() as tmp:
            p=Path(tmp);(p/'power.c').write_text(h)
            subprocess.run([os.environ.get('HOST_CC','cc'),'-std=c11','-Wall','-Wextra','-Werror',
                '-Wno-misleading-indentation','-Wno-parentheses','-fsanitize=address,undefined','-g',
                str(p/'power.c'),'-o',str(p/'power')],check=True)
            for case in ['wf_success','wf_recorded_xaga52','stage_rejected','rom_timeout','rom_retained',
                         'wf_cpu_running','wf_override','wf_dma_tx_stuck','wf_wrong_ip','wf_power_lost']:
                r=subprocess.run([str(p/'power'),case],capture_output=True,text=True,timeout=10)
                self.assertEqual(r.returncode,0,case+': '+r.stdout+r.stderr)

if __name__=='__main__':unittest.main()
