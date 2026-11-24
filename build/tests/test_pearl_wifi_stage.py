#!/usr/bin/env python3
"""Real pinned SOC7 images, physical-memory adapter contract and failed gates."""
from pathlib import Path
import os,subprocess,tempfile,unittest,importlib.util
ROOT=Path(__file__).resolve().parents[2]
class StageTests(unittest.TestCase):
    def test_actual_lk_handoff_and_native_adapter(self):
        with tempfile.TemporaryDirectory() as tmp:
            p=Path(tmp)
            for header in ['libkern/libkern.h','libkern/crypto/sha2.h','pexpert/device_tree.h']:
                h=p/header;h.parent.mkdir(parents=True,exist_ok=True);h.write_text('/* host harness declarations precede the actual adapter */\n')
            h=p/'vm/memory_types.h';h.parent.mkdir(parents=True);h.write_text('#define VM_WIMG_IO 7\n')
            flags=['-std=c11','-Wall','-Wextra','-Werror','-Wno-misleading-indentation',
                '-Wno-deprecated-declarations','-g','-no-pie','-fsanitize=address,undefined',
                '-I'+str(p),'-I'+str(ROOT/'application/include')]
            symbols={'__image_start':0x40080000,'__image_end':0x41880000,
                     '__wifi_payload_start':0x41000030,'__wifi_payload_end':0x41000030+1683132}
            subprocess.run([os.environ.get('HOST_CC','cc'),*flags,
                *[str(ROOT/f) for f in ['build/tests/pearl_wifi_handoff_test.c',
                'devices/mediatek/xiaomi-pearl/wifi.c','devices/mediatek/xiaomi-pearl/memory_map.c',
                'application/xnu/adt.c','application/memory/ranges.c','application/fdt/fdt.c',
                'application/wifi/pearl_stage.c','application/wifi/pearl_memory.c',
                'application/wifi/pearl_firmware.c','application/wifi/firmware.c']],
                *[f'-Wl,--defsym,{k}={v}' for k,v in symbols.items()],'-lcrypto','-o',str(p/'handoff')],check=True)
            subprocess.run([str(p/'handoff'),str(ROOT/'out/pearl/inputs/live.dtb'),
                            str(ROOT/'out/pearl/firmware/pearl-wifi.bin')],check=True,timeout=30,
                            env={**os.environ,'UBSAN_OPTIONS':'halt_on_error=1'})
    def test_pinned_bundle_staging_and_faults(self):
        spec=importlib.util.spec_from_file_location('prepare',ROOT/'build/prepare-pearl-wifi.py')
        prepare=importlib.util.module_from_spec(spec);spec.loader.exec_module(prepare)
        raw,_=prepare.bundle(ROOT/'out/pearl/wifi-reference/android-device/firmware')
        with tempfile.TemporaryDirectory() as tmp:
            p=Path(tmp);(p/'firmware.bin').write_bytes(raw)
            subprocess.run([os.environ.get('HOST_CC','cc'),'-std=c11','-Wall','-Wextra','-Werror','-g',
                '-fsanitize=address,undefined','-I'+str(ROOT/'application/include'),
                *[str(ROOT/f) for f in ['build/tests/pearl_wifi_stage_test.c','application/wifi/pearl_stage.c',
                'application/wifi/pearl_memory.c','application/wifi/pearl_firmware.c',
                'application/wifi/firmware.c','application/fdt/fdt.c']],'-lcrypto','-o',str(p/'stage')],check=True)
            subprocess.run([str(p/'stage'),str(p/'firmware.bin')],check=True,timeout=30,
                            env={**os.environ,'UBSAN_OPTIONS':'halt_on_error=1'})
    def test_current_power_probe_staging_gate(self):
        from test_pearl_wifi_wfsys import harness
        source=(ROOT/'devices/mediatek/xiaomi-pearl/xnu_wifi_power.c').read_text()
        source='\n'.join(l for l in source.splitlines() if not l.startswith('#include'))
        source=source.replace('return *(volatile uint32_t *)(base+off);','return checked_read(base,off);')
        source=source.replace('uint32_t value=*(volatile uint32_t *)(base+off);','uint32_t value=checked_read(base,off);')
        h=harness(source).replace('*(int *)v=4;','*(int *)v=5;')
        h=h.replace('W3 result=1; CONN off/protected','W4 result=1; CONN off/protected')
        h=h.replace('W3 result=0; CONN off/protected','W4 result=0; CONN off/protected')
        h=h.replace('pearl_wifi_power_probe();pearl_wifi_power_probe();',
                    'pearl_wifi_power_probe();pearl_wifi_power_probe();\n    if(is("wf_success"))assert(stage_calls==1);\n    if(is("checkpoint_rejected")){assert(!on&&!wf_on&&!stage_calls);return 0;}')
        h=h.replace('int success=is("wf_success")', 'int success=is("wf_success")')
        with tempfile.TemporaryDirectory() as tmp:
            p=Path(tmp);(p/'power.c').write_text(h)
            subprocess.run([os.environ.get('HOST_CC','cc'),'-std=c11','-Wall','-Wextra','-Werror',
                '-Wno-misleading-indentation','-Wno-parentheses','-fsanitize=address,undefined','-g',
                str(p/'power.c'),'-o',str(p/'power')],check=True)
            for case in ['wf_success','wf_recorded_xaga52','wf_cpu_running','wf_override',
                'wf_dma_tx_stuck','wf_dma_rx_stuck','wf_wrong_ip','wf_power_lost',
                'wf_on_timeout','wf_release_timeout','wf_protect_timeout','wf_off_timeout','stage_rejected','checkpoint_rejected']:
                with self.subTest(case=case):
                    r=subprocess.run([str(p/'power'),case],capture_output=True,text=True,timeout=10)
                    self.assertEqual(r.returncode,0,r.stdout+r.stderr)
if __name__=='__main__':unittest.main()
