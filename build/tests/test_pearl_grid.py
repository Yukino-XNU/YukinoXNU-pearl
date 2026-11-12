#!/usr/bin/env python3
"""Decode production v10 grid commands and every shader invocation through AS1."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from test_pearl_compute import harness as compute_harness
from test_pearl_csf_queue import replace_once, ROOT, FW

GRID_MODEL = r'''
static unsigned grid_submits,grid_stores;
static void execute_grid_shader(uint32_t *cs){
    unsigned slot=grid_submits-1;
    assert(slot<3&&cs[16]==SHADER_DESC+128&&cs[24]==SHADER_DESC+64);
    assert(cs[8]==SHADER_DESC+512+slot*64&&cs[9]==0x02000000);
    unsigned local=(cs[33]&1023)+1,groups=cs[37];
    const unsigned expected_local[]={1,32,64},expected_groups[]={32,4,4};
    assert(local==expected_local[slot]&&groups==expected_groups[slot]&&!cs[34]&&!cs[35]&&!cs[36]);
    uint32_t *spd=model_dma(1,cs[16]),*fau=model_dma(1,cs[8]);
    assert(spd[0]==0x80000018&&spd[1]==0x1000&&spd[2]==SHADER_CODE+256);
    permission(GRID_DATA,1,0);
    uint64_t *binary=model_dma(1,spd[2]);
    for(unsigned gid=0;gid<local*groups;++gid){
        if(is("g6_missing_last")&&gid==local*groups-1)continue;
        uint32_t r[64]={0};r[60]=is("g6_local_id")?gid%local:gid;
        for(unsigned ip=0;ip<8;ip++){
            uint64_t ins=binary[ip];unsigned op=(ins>>48)&511,dst=(ins>>40)&63;
            if(op==0x91){unsigned s=ins&255;r[dst]=s<64?r[s]:fau[s-128];}
            else if(op==0xa0){unsigned a=ins&255,b=(ins>>8)&255;assert(a<64);r[dst]=r[a]+(b<64?r[b]:fau[b-128]);}
            else{
                assert(op==0x61&&ip==7&&(ins>>59)==15);
                unsigned a=ins&63,v=(ins>>40)&63;assert(a==0&&v==2&&!r[a+1]);
                assert(r[a]==GRID_DATA+slot*4096+r[60]*4);
                uint32_t *target=model_dma(1,r[a]);*target=is("g6_wrong_value")?0:r[v];++grid_stores;
            }
        }
    }
    if(is("g6_output_guard"))*(uint32_t *)model_dma(1,GRID_DATA+slot*4096+2048)=0;
    if(is("g6_future_guard"))*(uint32_t *)model_dma(1,GRID_DATA+12288)=0;
    if(is("g6_scalar_corrupt"))*(uint32_t *)model_dma(1,SHADER_DATA)=0;
}
'''


def harness():
    h = compute_harness()
    h = replace_once(h, "static void execute_shader(uint32_t *cs){", GRID_MODEL + '''
static void execute_shader(uint32_t *cs){
    if(cs[16]==SHADER_DESC+128){execute_grid_shader(cs);return;}
''')
    h = replace_once(h, '++shader_submits;user_doorbell[0]=0;', '''int grid=*producer>GRID_RING_START;
    if(grid)++grid_submits;else ++shader_submits;
    unsigned attempt=grid?3+grid_submits:shader_submits;user_doorbell[0]=0;
    if(grid&&is("g6_timeout"))return;
    if(grid&&is("g6_mmu_fault")){gpu[0x2000/4]|=2;return;}
    if(grid&&is("g6_power_lost")){power=0;return;}
''')
    h = h.replace('*extract==72+(shader_submits-1)*PEARL_COMPUTE_CS_BYTES', '*extract==72+(attempt-1)*PEARL_COMPUTE_CS_BYTES')
    h = h.replace('*producer==72+shader_submits*PEARL_COMPUTE_CS_BYTES', '*producer==72+attempt*PEARL_COMPUTE_CS_BYTES')
    h = replace_once(h, 'if(!is("g5_extract_stuck"))*extract=*producer;', 'if(!is("g5_extract_stuck")&&!(grid&&is("g6_extract_stuck")))*extract=*producer;')
    h = replace_once(h, 'if(!is("g5_fence_missing"))*target=is("g5_fence_wrong")?0:r[v];',
                     'if(!is("g5_fence_missing")&&!(grid&&is("g6_fence_missing")))*target=is("g5_fence_wrong")?0:r[v];')
    h = replace_once(h, 'if(is("g5_sync_error"))target[1]=1;', 'if(is("g5_sync_error")||(grid&&is("g6_sync_error")))target[1]=1;')
    h = replace_once(h, 'if(is("g5_postflush_corrupt"))*(uint32_t *)model_dma(1,SHADER_DATA)=0;',
                     'if(is("g5_postflush_corrupt"))*(uint32_t *)model_dma(1,SHADER_DATA)=0;\n        if(is("g6_postflush_corrupt"))*(uint32_t *)model_dma(1,GRID_DATA)=0;')
    h = replace_once(h, 'pearl_csf_probe(6,powered,pause_ms,gpu)', 'pearl_csf_probe(7,powered,pause_ms,gpu)')
    h = h.replace('is("g5_success")', 'is("g6_success")')
    h = replace_once(h, 'is("g5_gpu_bus_fault")||is("g5_cs_fault")||is("g5_power_lost");',
                     'is("g5_gpu_bus_fault")||is("g5_cs_fault")||is("g5_power_lost")||is("g6_mmu_fault")||is("g6_power_lost");')
    h = replace_once(h, 'assert(shader_submits==3&&shader_stores==3&&shader_off==1);', '''assert(shader_submits==3&&shader_stores==3&&shader_off==1);
        assert(grid_submits==3&&grid_stores==416);
        assert(strstr(text,"GPU G6 grid post-stop/full-flush PASS cases=3/3"));''')
    h = replace_once(h, 'free(pool);free(firmware);return 0;', '''if(is("g6_mmu_fault")||is("g6_power_lost"))assert(!stops&&!flushes&&!l2_off);
    free(pool);free(firmware);return 0;''')
    return h


class GridTests(unittest.TestCase):
    def test_actual_multi_workgroup_ids_outputs_and_teardown(self):
        source = (ROOT / "devices/mediatek/xiaomi-pearl/xnu_csf.c").read_text()
        source = "\n".join(s for s in source.splitlines() if not s.startswith("#include"))
        cases = ("g6_success", "g6_local_id", "g6_missing_last", "g6_wrong_value", "g6_output_guard",
                 "g6_future_guard", "g6_scalar_corrupt", "g6_timeout", "g6_mmu_fault", "g6_power_lost",
                 "g6_extract_stuck", "g6_fence_missing", "g6_sync_error", "g6_postflush_corrupt",
                 "g4_stop_stuck", "g4_terminate_stuck", "g4_detach_stuck", "g5_off_stuck")
        with tempfile.TemporaryDirectory() as d:
            p = Path(d); (p / "grid.c").write_text(harness().replace("ACTUAL_SOURCE", source))
            subprocess.run([os.environ.get("HOST_CC", "cc"), "-std=c11", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", "-g", "-I"+str(ROOT / "application/include"),
                            str(p / "grid.c"), str(ROOT / "application/gpu/pearl_csf.c"), "-o", str(p / "grid")], check=True)
            for case in cases:
                with self.subTest(case=case):
                    r = subprocess.run([str(p / "grid"), case, str(FW)], capture_output=True, text=True, timeout=15)
                    self.assertEqual(r.returncode, 0, r.stdout+r.stderr)


if __name__ == "__main__":
    unittest.main()
