/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <lk/pearl_display_probe.h>

struct fixture {
    lk_u32 power[3], enable[2], ready[2], cg[2][3];
    lk_u64 fail_base;
    lk_u32 fail_offset, unstable, power_reads;
    unsigned reads, controller_reads, config_reads[2], visited[PEARL_DISPLAY_BLOCKS];
    lk_u32 timing, dsi_control, dsi_mode, ovl_enable, rdma_global;
};
static int read32(void *ctx,lk_u64 base,lk_u32 offset,lk_u32 *v)
{
    struct fixture *f=ctx;
    assert(!(offset&3) && offset<=0xffc);++f->reads;
    if(base==f->fail_base && offset==f->fail_offset)return -1;
    if(base==0x1c001000){
        assert(offset>=0xe64 && offset<=0xe6c);unsigned i=(offset-0xe64)/4;
        ++f->power_reads;*v=f->power[i];
        if(f->unstable && f->power_reads>3)*v^=1;
        return 0;
    }
    if(base==0x10001000){
        if(offset==0xc10 || offset==0xc20)*v=f->enable[(offset-0xc10)/16];
        else {assert(offset==0xc1c || offset==0xc2c);*v=f->ready[(offset-0xc1c)/16];}
        return 0;
    }
    unsigned pipe=base>=0x14400000;lk_u64 config=pipe?0x14400000:0x14000000;
    if(base==config && (offset==0x100 || offset==0x110 || offset==0x1a0)){
        ++f->config_reads[pipe];*v=f->cg[pipe][offset==0x100?0:offset==0x110?1:2];return 0;
    }
    ++f->controller_reads;
    /* A disabled clock/domain must never reach this callback. */
    assert(f->power[pipe]==0xc000000d && f->power[2]==0xc000000d);
    if(f->timing) {
        if(base==0x14017000) {
            if(offset==0x10)*v=f->dsi_control;
            else if(offset==0x14)*v=f->dsi_mode;
            else {assert(offset==0x164);*v=1U<<12;}
        } else if(base==config+0x6000) {
            if(offset==0x10)*v=f->rdma_global;
            else {assert(offset==0x124 || offset==0x12c);*v=(lk_u32)(base^offset);}
        } else {
            assert(base==config+0x2000 || base==config+0x4000);
            if(offset==0xc)*v=f->ovl_enable;
            else {assert(offset==0x244);*v=(lk_u32)(base^offset);}
        }
        return 0;
    }
    *v=(lk_u32)(base^offset);return 0;
}
static struct fixture active(void)
{
    struct fixture f={0};for(unsigned i=0;i<3;++i)f.power[i]=0xc000000d;return f;
}
static struct fixture timing_active(void)
{
    struct fixture f=active();f.timing=1;f.dsi_control=2;f.dsi_mode=1;
    f.ovl_enable=1;f.rdma_global=1;return f;
}
int main(void)
{
    struct pearl_display_snapshot s;
    assert(pearl_display_snapshot_capture(NULL,NULL,&s)==-1);
    assert(pearl_display_snapshot_capture(read32,NULL,NULL)==-1);
    struct fixture f=active();assert(!pearl_display_snapshot_capture(read32,&f,&s));
    assert(s.prerequisites_valid && s.stable && s.pipe_ready[0] && s.pipe_ready[1]);
    unsigned total=0;
    for(unsigned i=0;i<PEARL_DISPLAY_BLOCKS;++i){
        struct pearl_display_block *b=&s.blocks[i];assert(b->state==PEARL_DISP_COMPLETE);
        assert(b->count && b->count<=PEARL_DISPLAY_REGS);total+=b->count;
        for(unsigned j=0;j<b->count;++j){
            assert(b->regs[j].value==(lk_u32)(b->base^b->regs[j].offset));
            for(unsigned k=0;k<j;++k)assert(b->regs[k].offset!=b->regs[j].offset);
        }
    }
    assert(total==f.controller_reads && f.reads<500);
    assert(s.blocks[0].count==43 && s.blocks[1].count==25);
    assert(s.blocks[0].regs[14].offset==0xf40 && s.blocks[0].regs[15].offset==0xf4c);
    /* All acknowledgement/reset/isolation/SRAM prerequisites are real gates. */
    const unsigned changed[]={0,1,2,3,4,8,12,30,31};
    for(unsigned n=0;n<sizeof(changed)/sizeof(changed[0]);++n){
        f=active();f.power[2]^=1U<<changed[n];
        assert(!pearl_display_snapshot_capture(read32,&f,&s));
        assert(!s.pipe_ready[0] && !s.pipe_ready[1] && !f.controller_reads);
    }
    f=active();f.power[0]=0xffffffffU;f.power[1]=0;
    assert(!pearl_display_snapshot_capture(read32,&f,&s));assert(!f.controller_reads);
    /* Both enable and ready protection status forbid touching the fabric. */
    const lk_u32 shared0[]={1,4,16,64,1U<<8,1U<<9,1U<<30,1U<<31};
    const lk_u32 shared1[]={1U<<4,1U<<6,1U<<9,1U<<10,1U<<11};
    for(unsigned type=0;type<2;++type)for(unsigned bank=0;bank<2;++bank){
        const lk_u32 *bits=bank?shared1:shared0;unsigned count=bank?5:8;
        for(unsigned i=0;i<count;++i){f=active();(type?f.ready:f.enable)[bank]=bits[i];
            assert(!pearl_display_snapshot_capture(read32,&f,&s));assert(!f.controller_reads);}
    }
    f=active();f.enable[1]=1;assert(!pearl_display_snapshot_capture(read32,&f,&s));
    assert(s.pipe_ready[0] && !s.pipe_ready[1] && !f.config_reads[1]);
    /* All block clocks gated while APB remains on: only config routing read. */
    f=active();for(unsigned pipe=0;pipe<2;++pipe){
        f.cg[pipe][0]=0xffffffff;f.cg[pipe][1]=0xfffffffd;f.cg[pipe][2]=0xffffffff;
    }
    assert(!pearl_display_snapshot_capture(read32,&f,&s));
    for(unsigned i=0;i<15;++i)assert(s.blocks[i].state==PEARL_DISP_SKIPPED);
    assert(s.blocks[15].state==PEARL_DISP_COMPLETE && s.blocks[16].state==PEARL_DISP_COMPLETE);
    assert(s.blocks[17].state==PEARL_DISP_SKIPPED && s.blocks[18].state==PEARL_DISP_SKIPPED);
    f=active();f.cg[0][1]=2;f.cg[1][1]=2;
    assert(!pearl_display_snapshot_capture(read32,&f,&s));assert(!f.controller_reads);
    /* DSI also needs its dedicated FMM clock. */
    f=active();f.cg[0][0]=1U<<29;assert(!pearl_display_snapshot_capture(read32,&f,&s));
    assert(s.blocks[7].state==PEARL_DISP_SKIPPED && s.blocks[0].state==PEARL_DISP_COMPLETE);
    f=active();f.fail_base=0x1c001000;f.fail_offset=0xe68;
    assert(pearl_display_snapshot_capture(read32,&f,&s)==-1 && !s.prerequisites_valid && !f.controller_reads);
    f=active();f.fail_base=0x14000000;f.fail_offset=0x110;
    assert(!pearl_display_snapshot_capture(read32,&f,&s));assert(!s.pipe_ready[0] && s.pipe_ready[1]);
    f=active();f.fail_base=0x14002000;f.fail_offset=0x20;
    assert(!pearl_display_snapshot_capture(read32,&f,&s));
    assert(s.blocks[0].state==PEARL_DISP_READ_FAILED && s.blocks[0].count==1);
    assert(s.blocks[1].state==PEARL_DISP_COMPLETE);
    f=active();f.unstable=1;assert(!pearl_display_snapshot_capture(read32,&f,&s));assert(!s.stable);
    struct pearl_display_timing t;
    assert(pearl_display_timing_capture(NULL,NULL,&t)==-1);
    assert(pearl_display_timing_capture(read32,NULL,NULL)==-1);
    f=timing_active();assert(!pearl_display_timing_capture(read32,&f,&t));
    assert(t.prerequisites_valid && t.stable && t.pipe_readable[0] && t.pipe_readable[1]);
    assert(t.dsi_vfp_valid && t.dsi_vfp==(1U<<12) && t.ovl_roi_valid_mask==15 && t.rdma_line_valid_mask==3);
    assert(f.controller_reads==17 && f.reads<64);
    for(unsigned n=0;n<sizeof(changed)/sizeof(changed[0]);++n){
        f=timing_active();f.power[2]^=1U<<changed[n];
        assert(!pearl_display_timing_capture(read32,&f,&t));
        assert(!t.pipe_readable[0] && !t.pipe_readable[1] && !f.controller_reads);
    }
    f=timing_active();f.cg[0][1]=f.cg[1][1]=2;
    assert(!pearl_display_timing_capture(read32,&f,&t) && !f.controller_reads);
    f=timing_active();f.cg[0][0]=1U<<29;
    assert(!pearl_display_timing_capture(read32,&f,&t));
    assert(t.dsi_state==PEARL_DISP_SKIPPED && !t.dsi_vfp_valid);
    f=timing_active();f.cg[0][1]=1U<<12;
    assert(!pearl_display_timing_capture(read32,&f,&t));
    assert(t.ovl_state[1]==PEARL_DISP_SKIPPED && t.ovl_roi_valid_mask==13);
    f=timing_active();f.rdma_global=0;f.ovl_enable=0;
    assert(!pearl_display_timing_capture(read32,&f,&t));
    assert(!t.rdma_line_valid_mask && !t.ovl_roi_valid_mask && f.controller_reads==9);
    f=timing_active();f.rdma_global=0x11;f.dsi_control=6;
    assert(!pearl_display_timing_capture(read32,&f,&t) && !t.rdma_line_valid_mask && !t.dsi_vfp_valid);
    f=timing_active();f.dsi_mode=0;
    assert(!pearl_display_timing_capture(read32,&f,&t) && !t.dsi_vfp_valid);
    f=timing_active();f.fail_base=0x14017000;f.fail_offset=0x164;
    assert(!pearl_display_timing_capture(read32,&f,&t));
    assert(t.dsi_state==PEARL_DISP_READ_FAILED && !t.dsi_vfp_valid);
    f=timing_active();f.fail_base=0x14006000;f.fail_offset=0x12c;
    assert(!pearl_display_timing_capture(read32,&f,&t));
    assert(t.rdma_state[0]==PEARL_DISP_READ_FAILED && t.rdma_line_valid_mask==2);
    f=timing_active();f.fail_base=0x14004000;f.fail_offset=0x244;
    assert(!pearl_display_timing_capture(read32,&f,&t));
    assert(t.ovl_state[1]==PEARL_DISP_READ_FAILED && t.ovl_roi_valid_mask==13);
    f=timing_active();f.unstable=1;
    assert(!pearl_display_timing_capture(read32,&f,&t) && !t.stable);
    puts("Display D0: bounds, clock/domain/protection exclusions, partial failures and changed prerequisites PASS");
    puts("Display T1: passive timing, inactive/reset exclusions, valid masks and bounded read count PASS");
}
