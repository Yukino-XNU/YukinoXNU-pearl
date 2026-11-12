#!/usr/bin/env python3
"""Execute the production G4 state machine with real AS1 instruction fetch."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from test_pearl_csf_runtime import HARNESS as G3_HARNESS, ROOT, FW


def replace_once(text, before, after):
    assert text.count(before) == 1, before
    return text.replace(before, after, 1)


QUEUE_MODEL = r'''
static void model_queue_control(uint32_t *in,uint32_t *out){
    if(!is("g4_config_timeout"))out[0]=(out[0]&~0x406U)|(in[0]&0x406U);
    if(is("g4_global_fault"))out[0]|=1U<<27;
    if(!((in[2]^out[2])&1))return;
    if(!is("g4_db_stale"))out[2]=in[2];
    uint32_t *ci=dma(0x04004000),*co=dma(0x04005000);
    uint32_t *si=dma(0x04006000),*so=dma(0x04007000);
    unsigned cstate=ci[0]&7;
    if(!(is("g4_csg_start_timeout")&&cstate==1)&&
       !(is("g4_terminate_stuck")&&cstate==0&&(co[0]&7)==1))co[0]=(co[0]&~7U)|cstate;
    if((ci[2]^co[2])&1){
        co[2]=ci[2];unsigned state=si[0]&7;
        if((state==0||(co[0]&7)==1)&&!(is("g4_cs_start_timeout")&&state==1)&&
           !(is("g4_stop_stuck")&&state==0&&(so[0]&7)==1))so[0]=(so[0]&~7U)|state;
    }
}
static void model_queue_submit(void){
    assert(running&&power);++submits;user_doorbell[0]=0;
    uint32_t *ci=dma(0x04004000),*si=dma(0x04006000),*so=dma(0x04007000);
    assert((ci[0]&7)==1&&(so[0]&7)==1&&si[1]==0x100);
    assert(si[0x10/4]==QUEUE_RING&&si[0x18/4]==16384&&ci[0x50/4]==1);
    assert(ci[0x20/4]==0&&ci[0x28/4]==0&&ci[0x34/4]==0); /* No shader endpoints. */
    uint64_t *producer=dma(QUEUE_USER),*extract=dma(QUEUE_USER+4096);
    assert(*producer==submits*24ULL&&*extract==(submits-1)*24ULL);
    if(is("g4_submit_timeout"))return;
    if(is("g4_mmu_fault")){gpu[0x2000/4]=2;return;}
    if(is("g4_power_lost")){power=0;return;}
    uint32_t regs[256]={0};
    for(uint64_t at=*extract;at<*producer;at+=8){
        uint64_t instruction=*(uint64_t *)model_dma(1,QUEUE_RING+(uint32_t)at);
        unsigned op=instruction>>56,dest=(instruction>>48)&255;
        if(op==1){assert(dest<255);regs[dest]=(uint32_t)instruction;regs[dest+1]=(instruction>>32)&0xffff;}
        else if(op==2)regs[dest]=(uint32_t)instruction;
        else{
            assert(op==0x26);unsigned address=(instruction>>40)&255,value=(instruction>>32)&255;
            assert(address<255&&!regs[address+1]);
            uint32_t *target=model_dma(1,regs[address]);
            assert(regs[address]==QUEUE_RESULT);
            *target=is("g4_wrong_result")?0:regs[value];
            if(is("g4_guard"))target[16]=0;
            if(is("g4_sync_error"))target[1]=1;
        }
    }
    *extract=*producer;
}
'''


def harness():
    h = G3_HARNESS
    h = replace_once(h, "static uint32_t gpu[4096],doorbell[1024];",
                     "static uint32_t gpu[4096],doorbell[1024],user_doorbell[1024];\nstatic unsigned submits,as1_updates;")
    h = replace_once(h, 'assert(pa==0x13080000&&size==0x1000);return is("doorbell_map")?0:(uintptr_t)doorbell;',
                     'assert(size==0x1000);if(pa==0x13080000)return (uintptr_t)doorbell;\nassert(pa==0x13090000);return (uintptr_t)user_doorbell;')
    h = replace_once(h, "static void *dma(uint32_t va){\n    uint64_t pa=read64(0x2400);",
                     "static void *model_dma(unsigned as,uint32_t va){\n    uint64_t pa=read64(0x2400+as*0x40);")
    h = replace_once(h, "static void model_tick(void){",
                     "static void *dma(uint32_t va){return model_dma(0,va);}\n" + QUEUE_MODEL + "\nstatic void model_tick(void){")
    h = replace_once(h, "h[0]=is(\"bad_caps\")?0:0x1000001;",
                     'h[0]=is("g4_bad_version")?0x01020000:0x01010000;')
    h = replace_once(h, 'uint32_t *g=dma(0x04001000);g[5]=is("bad_group")?33:1;g[6]=16;',
                     '''uint32_t *g=dma(0x04001000);g[5]=1;g[6]=16;
        g[1]=0x04004000;g[2]=0x04005000;g[3]=is("g4_bad_suspend")?0:65536;
        g[17]=is("g4_alias")?g[1]:0x04006000;g[18]=0x04007000;''')
    a = h.index("    if(doorbell[0]){")
    b = h.index("    if(running&&gpu[0x700/4]==0)", a)
    h = h[:a] + '''    if(doorbell[0]){
        assert(running&&power);doorbell[0]=0;
        uint32_t *in=dma(0x04020000),*out=dma(0x04021000);
        if((in[0]^out[0])&0x100){++pings;out[0]=(out[0]&~0x100U)|(in[0]&0x100U);}
        model_queue_control(in,out);
    }
    if(user_doorbell[0])model_queue_submit();
    if(gpu[0x2458/4]){
        ++as1_updates;gpu[0x2458/4]=0;
        gpu[0x2000/4]|=1U<<17; /* CSF AS1 request completion. */
        if(read64(0x2440)){
            assert(running);
            if(is("g4_as1_busy"))gpu[0x2468/4]=1;
            if(is("g4_as1_readback"))gpu[0x2448/4]^=0x100;
        }else{
            assert(!running);
            if(is("g4_detach_stuck"))gpu[0x2468/4]=1;
        }
    }
''' + h[b:]
    h = replace_once(h, 'if(is("stale_irq"))gpu[0x1000/4]=1;',
                     '''if(is("stale_irq"))gpu[0x1000/4]=1;
    if(is("g4_no_as1"))gpu[0x18/4]&=~2U;
    if(is("g4_owned_as1"))gpu[0x2440/4]=0x53000000;''')
    a = h.index("    int result=pearl_csf_probe(4,")
    b = h.index("    free(pool);free(firmware);return 0;", a)
    h = h[:a] + '''    int result=pearl_csf_probe(5,powered,pause_ms,gpu);
    int retain=is("g4_stop_stuck")||is("g4_terminate_stuck")||is("g4_db_stale")||
        is("g4_as1_busy")||is("g4_mmu_fault")||is("g4_power_lost")||is("g4_detach_stuck");
    assert(result==(is("g4_success")?1:retain?-1:0));
    if(is("g4_success")){
        assert(boots==1&&pings==2&&submits==3&&stops==1&&flushes==1&&as1_updates==2);
        assert(!running&&!read64(0x2400)&&!read64(0x2440));
        assert(strstr(text,"command stream writeback PASS rounds=3"));
        assert(strstr(text,"CS0 STOP + CSG0 TERMINATE acknowledged"));
    }
    if(is("g4_stop_stuck")||is("g4_terminate_stuck")||is("g4_db_stale")||
       is("g4_mmu_fault")||is("g4_power_lost")){
        assert(!stops&&!flushes&&!l2_off&&read64(0x2440));
    }
    if(is("g4_no_as1")||is("g4_owned_as1"))assert(!boots&&!as1_updates);
    if(!retain&&boots){assert(!running&&stops==1&&l2_off==1);}
''' + h[b:]
    return h


class CsfQueueTests(unittest.TestCase):
    def test_actual_g4_fetch_writeback_and_failure_lifetimes(self):
        source = (ROOT / "devices/mediatek/xiaomi-pearl/xnu_csf.c").read_text()
        source = "\n".join(line for line in source.splitlines() if not line.startswith("#include"))
        cases = ("g4_success", "g4_no_as1", "g4_owned_as1", "g4_bad_version", "g4_bad_suspend",
                 "g4_alias", "g4_config_timeout", "g4_global_fault", "g4_as1_busy", "g4_as1_readback",
                 "g4_csg_start_timeout", "g4_cs_start_timeout", "g4_db_stale", "g4_submit_timeout",
                 "g4_wrong_result", "g4_guard", "g4_sync_error", "g4_stop_stuck", "g4_terminate_stuck",
                 "g4_mmu_fault", "g4_power_lost", "g4_detach_stuck")
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            fixture = path / "queue.c"
            fixture.write_text(harness().replace("ACTUAL_SOURCE", source))
            binary = path / "queue"
            subprocess.run([os.environ.get("HOST_CC", "cc"), "-std=c11", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", "-g", "-I" + str(ROOT / "application/include"),
                            str(fixture), str(ROOT / "application/gpu/pearl_csf.c"), "-o", str(binary)], check=True)
            for case in cases:
                with self.subTest(case=case):
                    result = subprocess.run([str(binary), case, str(FW)], capture_output=True, text=True, timeout=15)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
