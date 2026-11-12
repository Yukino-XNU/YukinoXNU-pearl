#!/usr/bin/env python3
"""Production v10 dispatch with independent CS/Valhall decoding and fault cases."""
import importlib.util
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from test_pearl_csf_queue import harness as queue_harness, replace_once, ROOT, FW

MODEL = r'''
static unsigned shader_submits,shader_stores,shader_off;
static void permission(uint32_t va,unsigned writable,unsigned executable){
    uint64_t pa=read64(0x2440),entry=0;
    for(unsigned level=0;level<4;level++){
        uint64_t *table=(void *)(pool+pa-handoff_data[3]);
        entry=table[((uint64_t)va>>(39-level*9))&511];
        assert((entry&3)==3);pa=entry&0x000000fffffff000ULL;
    }
    assert((entry&0xc0)==(writable?0x40:0xc0));
    assert(!!(entry&(1ULL<<54))==!executable);
}
static void execute_shader(uint32_t *cs){
    assert(cs[0]==0&&!cs[1]&&cs[9]==0x02000000&&cs[16]==SHADER_DESC&&!cs[17]);
    assert(cs[24]==SHADER_DESC+64&&!cs[25]&&cs[33]==0);
    assert(!cs[34]&&!cs[35]&&!cs[36]&&cs[37]==1&&cs[38]==1&&cs[39]==1);
    permission(SHADER_CODE,0,1);permission(SHADER_DESC,0,0);permission(SHADER_DATA,1,0);
    permission(QUEUE_RING,0,0);permission(QUEUE_RESULT,1,0);
    uint32_t *spd=model_dma(1,cs[16]),*tsd=model_dma(1,cs[24]);
    assert(spd[0]==0x80000018&&spd[1]==0&&spd[2]==SHADER_CODE&&spd[3]==0);
    assert(!tsd[0]&&tsd[1]==31);
    uint32_t *uniforms=model_dma(1,cs[8]);
    uint64_t *binary=model_dma(1,spd[2]);uint32_t r[64]={0};
    for(unsigned ip=0;ip<5;ip++){
        uint64_t ins=binary[ip];unsigned op=(ins>>48)&511,dst=(ins>>40)&63;
        if(op==0x91){unsigned src=ins&255;assert(src>=128&&src<132);r[dst]=uniforms[src-128];}
        else if(op==0xa0){unsigned a=ins&255,b=(ins>>8)&255;assert(a<64&&b>=128&&b<132);r[dst]=r[a]+uniforms[b-128];}
        else{
            assert(op==0x61&&ip==4&&(ins>>59)==15); /* STORE.i32.end */
            unsigned address=ins&63,source=(ins>>40)&63;
            assert(address==0&&source==2&&!r[address+1]);
            assert(r[address]==SHADER_DATA+(shader_submits-1)*128);
            if(!is("g5_missing_store")){
                uint32_t *target=model_dma(1,r[address]);
                *target=is("g5_wrong_sum")?0:r[source];++shader_stores;
                if(is("g5_output_guard"))target[1]=0;
                if(is("g5_future_guard"))*(uint32_t *)model_dma(1,SHADER_DATA+1024)=0;
            }
        }
    }
    gpu[0x140/4]=is("g5_foreign_ready")?0x80000000:1;
    if(is("g5_trans_stuck"))gpu[0x200/4]=1;
    if(is("g5_tiler_stuck"))gpu[0x150/4]=1;
    if(is("g5_stack_stuck"))gpu[0xe40/4]=1;
}
static void model_queue_submit(void){
    uint64_t *producer=dma(QUEUE_USER),*extract=dma(QUEUE_USER+4096);
    if(*producer<=72){model_queue_submit_g4();return;}
    ++shader_submits;user_doorbell[0]=0;
    uint32_t *ci=dma(0x04004000),*gi=dma(0x04020000);
    assert(ci[0x20/4]==1&&ci[0x28/4]==0&&ci[0x34/4]==1);
    assert(gi[0x18/4]==1&&gi[0x14/4]==4); /* ceil(300us*13MHz/1024) */
    assert(*extract==72+(shader_submits-1)*PEARL_COMPUTE_CS_BYTES);
    assert(*producer==72+shader_submits*PEARL_COMPUTE_CS_BYTES);
    if(is("g5_submit_timeout"))return;
    if(is("g5_mmu_fault")){gpu[0x2000/4]=2;return;}
    if(is("g5_gpu_bus_fault")){gpu[0x20/4]|=1;gpu[0x3c/4]=0x80;return;}
    if(is("g5_completion_only"))gpu[0x2000/4]|=3U<<16;
    if(is("g5_cs_fault")){((uint32_t *)dma(0x04007000))[0]|=1U<<30;return;}
    if(is("g5_power_lost")){power=0;return;}
    uint32_t r[256]={0};unsigned resource=0,ran=0,waited=0,flushed=0,fenced=0;
    for(uint64_t at=*extract;at<*producer;at+=8){
        uint64_t ins=*(uint64_t *)model_dma(1,QUEUE_RING+(uint32_t)at);
        unsigned op=ins>>56,dst=(ins>>48)&255;
        if(op==1){r[dst]=(uint32_t)ins;r[dst+1]=(ins>>32)&65535;}
        else if(op==2)r[dst]=(uint32_t)ins;
        else if(op==0x17)assert((ins&255)==0x10); /* v10 scoreboard, not v14 SET_STATE */
        else if(op==0x22)resource=ins&1;
        else if(op==4){assert(resource&&(ins&0xffff)==1);execute_shader(r);ran=1;}
        else if(op==3){if(((ins>>16)&255)&1){assert(ran);waited=1;}}
        else if(op==0x24){if(ran){assert(waited&&(ins&0xff)==0x11);flushed=1;}else assert((ins&0xfff)==0x233);}
        else{
            assert(op==0x26&&flushed&&!resource);unsigned a=(ins>>40)&255,v=(ins>>32)&255;
            assert(a==40&&v==42&&!r[41]&&r[a]==QUEUE_RESULT&&(ins&1));
            uint32_t *target=model_dma(1,r[a]);
            if(!is("g5_fence_missing"))*target=is("g5_fence_wrong")?0:r[v];
            if(is("g5_sync_error"))target[1]=1;
            if(is("g5_fence_guard"))target[16]=0;
            fenced=1;
        }
    }
    assert(ran&&fenced);
    if(!is("g5_extract_stuck"))*extract=*producer;
}
'''


def harness():
    h = queue_harness()
    h = replace_once(h, "static void model_queue_submit(void){", "static void model_queue_submit_g4(void){")
    h = replace_once(h, "static void model_tick(void){", MODEL + "\nstatic void model_tick(void){")
    h = h.replace("out[0]&~0x406U", "out[0]&~0x40eU").replace("in[0]&0x406U", "in[0]&0x40eU")
    h = replace_once(h, 'if(is("g4_global_fault"))out[0]|=1U<<27;',
                     'if(is("g5_timer_timeout"))out[0]&=~8U;\n    if(is("g4_global_fault"))out[0]|=1U<<27;')
    h = h.replace("ci[0x20/4]==0&&ci[0x28/4]==0&&ci[0x34/4]==0", "ci[0x20/4]==1&&ci[0x28/4]==0&&ci[0x34/4]==1")
    h = replace_once(h, "if(!power)return;", '''if(!power)return;
    if(gpu[0x1c0/4]){assert(!running&&flushes==1);++shader_off;gpu[0x1c0/4]=0;
        if(!is("g5_off_stuck"))gpu[0x140/4]=0;
        if(is("g5_postflush_corrupt"))*(uint32_t *)model_dma(1,SHADER_DATA)=0;
    }
    if(gpu[0x1d0/4]){assert(!running);gpu[0x1d0/4]=0;if(!is("g5_tiler_stuck"))gpu[0x150/4]=0;}
''')
    h = replace_once(h, "g[17]=is(\"g4_alias\")?g[1]:0x04006000;g[18]=0x04007000;",
                     'g[17]=is("g4_alias")?g[1]:0x04006000;g[18]=0x04007000;g[16]=is("g5_no_compute")?0x6085f:0x7085f;')
    h = replace_once(h, 'int result=pearl_csf_probe(5,powered,pause_ms,gpu);', '''gpu[0x100/4]=0x00130013;
    if(is("g5_initial_ready"))gpu[0x140/4]=1;
    if(is("g5_initial_stack"))gpu[0xe40/4]=1;
    if(is("g5_wrong_present"))gpu[0x100/4]=3;
    int result=pearl_csf_probe(6,powered,pause_ms,gpu);''')
    h = h.replace('is("g4_success")', 'is("g5_success")')
    h = replace_once(h, 'is("g4_detach_stuck");', '''is("g4_detach_stuck")||is("g5_off_stuck")||is("g5_trans_stuck")||
        is("g5_tiler_stuck")||is("g5_stack_stuck")||is("g5_foreign_ready")||is("g5_mmu_fault")||
        is("g5_gpu_bus_fault")||is("g5_cs_fault")||is("g5_power_lost");''')
    h = h.replace('is("g5_success")', '(is("g5_success")||is("g5_completion_only"))')
    h = replace_once(h, 'assert(!running&&!read64(0x2400)&&!read64(0x2440));', '''assert(!running&&!read64(0x2400)&&!read64(0x2440));
        assert(shader_submits==3&&shader_stores==3&&shader_off==1);
        assert(strstr(text,"shader arithmetic post-stop/full-flush PASS cases=3/3"));''')
    h = replace_once(h, 'free(pool);free(firmware);return 0;', '''if(is("g5_initial_ready")||is("g5_initial_stack")||is("g5_wrong_present"))assert(!boots);
    if(is("g5_no_compute"))assert(!shader_submits);
    if(is("g5_mmu_fault")||is("g5_gpu_bus_fault")||is("g5_cs_fault")||is("g5_power_lost"))assert(!stops&&!flushes&&!l2_off);
    if(is("g5_off_stuck")||is("g5_trans_stuck")||is("g5_tiler_stuck")||is("g5_stack_stuck")||is("g5_foreign_ready"))assert(!l2_off&&read64(0x2440));
    free(pool);free(firmware);return 0;''')
    return h


class ComputeTests(unittest.TestCase):
    def test_pinned_generator_and_v10_descriptors(self):
        spec = importlib.util.spec_from_file_location("prepare_compute", ROOT / "build/prepare-pearl-compute.py")
        module = importlib.util.module_from_spec(spec); spec.loader.exec_module(module)
        header, report = module.generate(module.REFERENCE)
        self.assertEqual(header, (ROOT / "application/include/lk/pearl_compute.h").read_text())
        self.assertEqual(report["cs_bytes"], 216)
        self.assertEqual(report["spd_hex"], "18000080000000000000011000000000" + "00"*16)
        self.assertEqual(report["shader_hex"], "8000000000c091008100000000c191008200000000c291000283000000c2a0000000001802426178")

    def test_production_dispatch_and_cleanup(self):
        source = (ROOT / "devices/mediatek/xiaomi-pearl/xnu_csf.c").read_text()
        source = "\n".join(s for s in source.splitlines() if not s.startswith("#include"))
        cases = ("g5_success", "g5_initial_ready", "g5_initial_stack", "g5_wrong_present", "g5_no_compute",
                 "g5_submit_timeout", "g5_missing_store", "g5_wrong_sum", "g5_output_guard", "g5_future_guard",
                 "g5_fence_missing", "g5_fence_wrong", "g5_sync_error", "g5_fence_guard", "g5_extract_stuck",
                 "g5_mmu_fault", "g5_gpu_bus_fault", "g5_cs_fault", "g5_power_lost", "g5_off_stuck", "g5_trans_stuck",
                 "g5_tiler_stuck", "g5_stack_stuck", "g5_foreign_ready", "g5_postflush_corrupt",
                 "g4_stop_stuck", "g4_terminate_stuck", "g4_detach_stuck", "g4_config_timeout",
                 "g5_timer_timeout", "g4_global_fault", "g5_completion_only")
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory); fixture = path / "compute.c"; binary = path / "compute"
            fixture.write_text(harness().replace("ACTUAL_SOURCE", source))
            subprocess.run([os.environ.get("HOST_CC", "cc"), "-std=c11", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", "-g", "-I" + str(ROOT / "application/include"),
                            str(fixture), str(ROOT / "application/gpu/pearl_csf.c"), "-o", str(binary)], check=True)
            for case in cases:
                with self.subTest(case=case):
                    result = subprocess.run([str(binary), case, str(FW)], capture_output=True, text=True, timeout=15)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
