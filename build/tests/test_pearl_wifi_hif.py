#!/usr/bin/env python3
import os,subprocess,tempfile,unittest
from pathlib import Path
from test_pearl_wifi_power import ROOT
class HifTests(unittest.TestCase):
    def test_readonly_register_profile_and_ownership_faults(self):
        with tempfile.TemporaryDirectory() as tmp:
            out=Path(tmp)/'hif'
            subprocess.run([os.environ.get('HOST_CC','cc'),'-std=c11','-Wall','-Wextra','-Werror',
                '-Wno-misleading-indentation','-g','-fsanitize=address,undefined',
                '-I'+str(ROOT/'application/include'),str(ROOT/'build/tests/pearl_wifi_hif_test.c'),
                str(ROOT/'application/wifi/pearl_hif.c'),'-o',str(out)],check=True)
            subprocess.run([str(out)],check=True,timeout=30)
    def test_mode8_stage_rom_and_cleanup(self):
        from test_pearl_wifi_wfsys import harness
        src=(ROOT/'devices/mediatek/xiaomi-pearl/xnu_wifi_power.c').read_text()
        src='\n'.join(l for l in src.splitlines() if not l.startswith('#include'))
        src=src.replace('return *(volatile uint32_t *)(base+off);','return checked_read(base,off);')
        src=src.replace('uint32_t value=*(volatile uint32_t *)(base+off);','uint32_t value=checked_read(base,off);')
        h=harness(src).replace('*(int *)v=4;','*(int *)v=8;')
        h=h.replace('W3 result=1; CONN off/protected','W7 result=1; CONN off/protected').replace('W3 result=0; CONN off/protected','W7 result=0; CONN off/protected')
        h=h.replace('assert(ready(arg));return 1;',
            'assert(ready(arg)&&stage_calls==1);return is("hif_retained")?-1:is("hif_rejected")?0:1;')
        h=h.replace('if(success){','if(is("hif_retained")){assert(!off&&!wf_off&&hif_calls==1);return 0;}\n    if(success){assert(hif_calls==1);')
        with tempfile.TemporaryDirectory() as tmp:
            p=Path(tmp);(p/'power.c').write_text(h)
            subprocess.run([os.environ.get('HOST_CC','cc'),'-std=c11','-Wall','-Wextra','-Werror',
                '-Wno-misleading-indentation','-Wno-parentheses','-g','-fsanitize=address,undefined',
                str(p/'power.c'),'-o',str(p/'power')],check=True)
            for case in ['wf_success','wf_recorded_xaga52','stage_rejected','hif_rejected','hif_retained',
                         'wf_cpu_running','wf_dma_tx_stuck','wf_wrong_ip','wf_power_lost']:
                r=subprocess.run([str(p/'power'),case],capture_output=True,text=True,timeout=10)
                self.assertEqual(r.returncode,0,case+': '+r.stdout+r.stderr)
if __name__=='__main__':unittest.main()
