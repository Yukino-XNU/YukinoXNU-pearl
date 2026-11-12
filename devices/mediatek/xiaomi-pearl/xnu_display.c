/* SPDX-License-Identifier: MIT */
/* First-graphics-frame MT6895 display observation. No ownership change,
 * interrupt ACK, clock/power write, DMA mapping or panel command is issued. */
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <lk/xnu_console.h>
#include <lk/pearl_display_probe.h>

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
static lk_u32 started;
static struct pearl_display_snapshot snapshot;
static struct { lk_u64 physical; vm_offset_t virtual_address; } mappings[24];
static unsigned mapping_count;

static int read32(void *context, lk_u64 base, lk_u32 offset, lk_u32 *value)
{
    (void)context;
    if ((base & 0xfff) || (offset & 3) || offset>0xffc || !value) return -1;
    unsigned i;
    for (i=0;i<mapping_count;++i) if (mappings[i].physical==base) break;
    if (i==mapping_count) {
        if (i>=sizeof(mappings)/sizeof(mappings[0])) return -1;
        vm_offset_t address=ml_io_map(base,0x1000);
        if (!address) return -1;
        mappings[i].physical=base;mappings[i].virtual_address=address;++mapping_count;
    }
    *value=*(volatile lk_u32 *)(mappings[i].virtual_address+offset);
    return 0;
}

void pearl_display_probe_present(void)
{
    /* Console output alone must never trigger a display-controller read. */
    if (!yukino_console_graphics_active() ||
        __atomic_exchange_n(&started,1,__ATOMIC_ACQ_REL)) return;
    lk_u32 enabled=0;
    PE_parse_boot_argn("disp-probe",&enabled,sizeof(enabled));
    if (enabled!=1) return;
    DTEntry node;const void *value;unsigned size;
    const char compatible[]="mediatek,mt6895-inherited-display";
    if (SecureDTLookupEntry(NULL,"/yukino-framebuffer",&node)!=kSuccess ||
        SecureDTGetProperty(node,"compatible",&value,&size)!=kSuccess ||
        size!=sizeof(compatible) || memcmp(value,compatible,size)) return;
    struct lk_framebuffer fb;
    if (yukino_console_framebuffer(&fb)) return;
    printf("YukinoXNU: DISP D0 first graphics; inherited fb=%llx %ux%u stride=%u; read-only, ownership unchanged\n",
        (unsigned long long)fb.base,fb.width,fb.height,fb.stride);
    int result=pearl_display_snapshot_capture(read32,NULL,&snapshot);
    printf("YukinoXNU: DISP D0 result=%d prereq=%u stable=%u power=%08x/%08x/%08x protect=%08x/%08x ready=%08x/%08x\n",
        result,snapshot.prerequisites_valid,snapshot.stable,snapshot.power[0],snapshot.power[1],snapshot.power[2],
        snapshot.protect_enable[0],snapshot.protect_enable[1],snapshot.protect_ready[0],snapshot.protect_ready[1]);
    for (unsigned pipe=0;pipe<2;++pipe)
        printf("YukinoXNU: DISP D0 pipe=%u ready=%u CG=%08x/%08x/%08x\n",pipe,
            snapshot.pipe_ready[pipe],snapshot.clocks[pipe][0],snapshot.clocks[pipe][1],snapshot.clocks[pipe][2]);
    for (unsigned i=0;i<PEARL_DISPLAY_BLOCKS;++i) {
        const struct pearl_display_block *b=&snapshot.blocks[i];
        printf("YukinoXNU: DISP D0 block=%u pa=%llx kind=%u pipe=%u layers=%u state=%u count=%u\n",
            i,(unsigned long long)b->base,b->kind,b->pipe,b->layers,b->state,b->count);
        unsigned j=0;
        for (;j+4<=b->count;j+=4)
            printf("YukinoXNU: DISP D0 regs b=%u %03x=%08x %03x=%08x %03x=%08x %03x=%08x\n",i,
                b->regs[j].offset,b->regs[j].value,b->regs[j+1].offset,b->regs[j+1].value,
                b->regs[j+2].offset,b->regs[j+2].value,b->regs[j+3].offset,b->regs[j+3].value);
        for (;j<b->count;++j)
            printf("YukinoXNU: DISP D0 regs b=%u %03x=%08x\n",i,b->regs[j].offset,b->regs[j].value);
    }
    printf("YukinoXNU: DISP D0 done; no takeover/flip; DMA addresses not proven physical\n");
}
