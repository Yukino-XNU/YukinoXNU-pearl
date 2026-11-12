/* SPDX-License-Identifier: MIT */
#include <lk/pearl_display_probe.h>

/* Register facts from the MT6895 vendor DRM driver and pearl live FDT.
 * Power/gates are prerequisites for reads, never enabled here. */
#define SPM 0x1c001000ULL
#define INFRA 0x10001000ULL
static const lk_u32 power_offsets[] = {0xe64, 0xe68, 0xe6c};
static const lk_u32 cg_offsets[] = {0x100, 0x110, 0x1a0};
struct block_description {
    lk_u32 offset, pipe, kind, layers, gate, mask, extra_gate0;
};
static const struct block_description descriptions[PEARL_DISPLAY_BLOCKS] = {
    {0x2000,0,PEARL_DISP_OVL,4,0,1U<<1,0},
    {0x3000,0,PEARL_DISP_OVL,2,1,1U<<8,0},
    {0x4000,0,PEARL_DISP_OVL,2,1,1U<<12,0},
    {0x6000,0,PEARL_DISP_RDMA,0,0,1U<<9,0},
    {0x1c000,0,PEARL_DISP_RDMA,0,0,1U<<10,0},
    {0x1000,0,PEARL_DISP_MUTEX,0,0,1U,0},
    {0x15000,0,PEARL_DISP_DSC,0,0,1U<<27,0},
    {0x17000,0,PEARL_DISP_DSI,0,2,1U,1U<<29},
    {0x2000,1,PEARL_DISP_OVL,4,0,1U<<1,0},
    {0x3000,1,PEARL_DISP_OVL,2,1,1U<<8,0},
    {0x4000,1,PEARL_DISP_OVL,2,1,1U<<12,0},
    {0x6000,1,PEARL_DISP_RDMA,0,0,1U<<9,0},
    {0x1c000,1,PEARL_DISP_RDMA,0,0,1U<<10,0},
    {0x1000,1,PEARL_DISP_MUTEX,0,0,1U,0},
    {0x15000,1,PEARL_DISP_DSC,0,0,1U<<27,0},
    {0,0,PEARL_DISP_CONFIG,0,1,2U,0},
    {0,1,PEARL_DISP_CONFIG,0,1,2U,0},
    {0x21000,0,PEARL_DISP_LARB,0,1,1U<<20,0},
    {0x21000,1,PEARL_DISP_LARB,0,1,1U<<20,0},
};
static lk_u64 config_base(lk_u32 pipe)
{ return pipe ? 0x14400000ULL : 0x14000000ULL; }
static int power_on(lk_u32 value)
{
    /* Both power ACKs, ON/ON_2ND and reset released; no isolation, clock
     * disable, SRAM power-down or SRAM power-down ACK. Reject all-ones. */
    return (value & 0xc000111fU) == 0xc000000dU;
}
static int add(pearl_display_read32 read, void *ctx,
    struct pearl_display_block *b, lk_u32 offset)
{
    if (b->count >= PEARL_DISPLAY_REGS || offset > 0xffc || (offset & 3)) return -1;
    struct pearl_display_register *r = &b->regs[b->count];
    r->offset = offset;
    if (read(ctx,b->base,offset,&r->value)) return -1;
    ++b->count;
    return 0;
}
static int list(pearl_display_read32 read, void *ctx,
    struct pearl_display_block *b, const lk_u32 *offsets, lk_u32 count)
{
    for (lk_u32 i=0;i<count;++i)
        if (add(read,ctx,b,offsets[i])) return -1;
    return 0;
}
#define SAMPLE(offsets) list(read,ctx,b,offsets,sizeof(offsets)/sizeof((offsets)[0]))
static int sample_block(pearl_display_read32 read, void *ctx,
    struct pearl_display_block *b)
{
    if (b->kind == PEARL_DISP_OVL) {
        const lk_u32 offsets[] = {0xc,0x20,0x24,0x2c,0x2d0,0x324,0x8};
        const lk_u32 layer_offsets[] = {0x30,0x38,0x3c,0x40,0x44,0x4c,0xc0,0xf40,0xf4c};
        if (SAMPLE(offsets)) return -1;
        for (lk_u32 l=0;l<b->layers;++l)
            for (lk_u32 j=0;j<sizeof(layer_offsets)/sizeof(layer_offsets[0]);++j)
                if (add(read,ctx,b,layer_offsets[j]+0x20*l)) return -1;
    } else if (b->kind == PEARL_DISP_RDMA) {
        const lk_u32 offsets[] = {0x4,0x10,0x14,0x18,0x24,0x2c,0xf00,0xf10,
            0x120,0x124,0x128,0x12c};
        return SAMPLE(offsets);
    } else if (b->kind == PEARL_DISP_MUTEX) {
        const lk_u32 offsets[] = {0x4,0x8};
        if (SAMPLE(offsets)) return -1;
        for (lk_u32 id=0;id<10;++id) {
            const lk_u32 members[] = {0x20+0x20*id,0x2c+0x20*id,
                0x30+0x20*id,0x34+0x20*id};
            if (SAMPLE(members)) return -1;
        }
    } else if (b->kind == PEARL_DISP_DSC) {
        const lk_u32 offsets[] = {0,0x8,0x14,0x18,0x1c,0x20,0x24,0x28,
            0x30,0x34,0x38,0x3c,0x80,0x84,0x88,0x8c,0x200};
        return SAMPLE(offsets);
    } else if (b->kind == PEARL_DISP_DSI) {
        const lk_u32 offsets[] = {0,0xc,0x10,0x14,0x18,0x1c,0x20,0x24,
            0x28,0x2c,0x30,0x34,0x38,0x50,0x54,0x58,0x104,0x160};
        return SAMPLE(offsets);
    } else if (b->kind == PEARL_DISP_CONFIG) {
        const lk_u32 offsets[] = {0xb00,0xb04,0xb08,0xf08,0xf0c,0xf10,0xf24,0xf34,0xf38,0xf3c,
            0xf40,0xf58,0xf5c,0xf84,0xf88,0xf98,0xfcc,0xfd4,0xfd8,0xfdc};
        return SAMPLE(offsets);
    } else if (b->kind == PEARL_DISP_LARB) {
        // OVL body/header and RDMA0 ports in pearl's live FDT. MMU enable
        // is NONSEC_CON bit0, bank selection is also retained as raw data.
        for (lk_u32 port=0;port<=12;++port)
            if (add(read,ctx,b,0x380+4*port)) return -1;
    } else return -1;
    return 0;
}
#undef SAMPLE

int pearl_display_snapshot_capture(pearl_display_read32 read, void *ctx,
    struct pearl_display_snapshot *s)
{
    if (!read || !s) return -1;
    *s = (struct pearl_display_snapshot){0};
    for (lk_u32 i=0;i<3;++i)
        if (read(ctx,SPM,power_offsets[i],&s->power[i])) return -1;
    for (lk_u32 i=0;i<2;++i) {
        if (read(ctx,INFRA,0xc10+0x10*i,&s->protect_enable[i]) ||
            read(ctx,INFRA,0xc1c+0x10*i,&s->protect_ready[i])) return -1;
    }
    s->prerequisites_valid=1;
    for (lk_u32 pipe=0;pipe<2;++pipe) {
        /* DISP0 crosses both protection banks. DISP1 adds its own bits. */
        lk_u32 mask0=0xc0000355U,mask1=0xe50U | (pipe ? 0x300fU : 0);
        if (!power_on(s->power[2]) || !power_on(s->power[pipe]) ||
            ((s->protect_enable[0]|s->protect_ready[0]) & mask0) ||
            ((s->protect_enable[1]|s->protect_ready[1]) & mask1)) continue;
        int valid=1;
        for (lk_u32 j=0;j<3;++j)
            if (read(ctx,config_base(pipe),cg_offsets[j],&s->clocks[pipe][j])) valid=0;
        /* APB_BUS gate is active-low, just like the block gates. */
        if (valid && !(s->clocks[pipe][1] & 2U)) s->pipe_ready[pipe]=1;
    }
    for (lk_u32 i=0;i<PEARL_DISPLAY_BLOCKS;++i) {
        const struct block_description *d=&descriptions[i];
        struct pearl_display_block *b=&s->blocks[i];
        b->base=config_base(d->pipe)+d->offset;
        b->kind=d->kind;b->pipe=d->pipe;b->layers=d->layers;
        if (!s->pipe_ready[d->pipe] ||
            (s->clocks[d->pipe][d->gate] & d->mask) ||
            (s->clocks[d->pipe][0] & d->extra_gate0)) continue;
        b->state=sample_block(read,ctx,b) ? PEARL_DISP_READ_FAILED : PEARL_DISP_COMPLETE;
    }
    /* Detect changed prerequisites; a non-atomic snapshot never proves the
     * displayed buffer, a fresh vblank, DMA ownership or IOMMU translation. */
    s->stable=1;
    for (lk_u32 i=0;i<3;++i) {
        lk_u32 after=0;
        if (read(ctx,SPM,power_offsets[i],&after) || after!=s->power[i]) s->stable=0;
    }
    for (lk_u32 i=0;i<2;++i) {
        lk_u32 enabled=0,ready=0;
        if (read(ctx,INFRA,0xc10+0x10*i,&enabled) || enabled!=s->protect_enable[i] ||
            read(ctx,INFRA,0xc1c+0x10*i,&ready) || ready!=s->protect_ready[i]) s->stable=0;
        if (s->pipe_ready[i]) for (lk_u32 j=0;j<3;++j) {
            lk_u32 after=0;
            if (read(ctx,config_base(i),cg_offsets[j],&after) || after!=s->clocks[i][j]) s->stable=0;
        }
    }
    return 0;
}
