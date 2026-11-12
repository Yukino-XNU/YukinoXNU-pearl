/* SPDX-License-Identifier: MIT */
/* Owned-memory G610 CSF probes, following the MT6895 Panthor register map
 * and stock firmware interface. Level6 adds private v10 shader arithmetic.
 * CPU and GPU data/table mappings are Normal-NC with explicit barriers;
 * coherent access and application rendering are separate later stages. */
#include <libkern/libkern.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
#include <pexpert/device_tree.h>
#include <lk/pearl_csf.h>
#include <lk/pearl_compute.h>
#include <lk/pearl_clear.h>
#include <lk/pearl_native.h>

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern vm_offset_t ml_io_map_wcomb(vm_offset_t, vm_size_t);

struct csf_queue {
    struct pearl_csf_plan memory;
    vm_offset_t doorbell;
    uint32_t gi,go,ci,co,si,so;
    uint64_t saved_attr;
    unsigned completed;
    unsigned shader_completed, shader_timer;
    uint64_t shader_mask;
    int compute,grid,clear;
    unsigned grid_completed,clear_completed;
    int touched,installed;
};
struct csf_probe {
    vm_offset_t gpu, doorbell;
    int (*powered)(void *);
    void (*pause)(void *);
    void *cookie;
    struct pearl_csf_plan plan;
    struct csf_queue queue;
};

static void barrier(void)
{
#if defined(__aarch64__)
    __asm__ volatile("dsb sy" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}
static uint32_t rd(struct csf_probe *p, unsigned off)
{
    if (!p->powered(p->cookie)) return UINT32_MAX;
    return *(volatile uint32_t *)(p->gpu+off);
}
static uint64_t rd64(struct csf_probe *p, unsigned off)
{
    uint32_t lo=rd(p,off), hi=rd(p,off+4);
    return (uint64_t)hi<<32 | lo;
}
static int wr(struct csf_probe *p, unsigned off, uint32_t value)
{
    if (!p->powered(p->cookie)) return 0;
    *(volatile uint32_t *)(p->gpu+off)=value; barrier(); return 1;
}
static int wr64(struct csf_probe *p, unsigned off, uint64_t value)
{
    return wr(p,off,(uint32_t)value) && wr(p,off+4,(uint32_t)(value>>32));
}
static int wait_bits(struct csf_probe *p, unsigned off, uint32_t mask,
                     uint32_t wanted, unsigned ms)
{
    uint64_t end;
    clock_interval_to_deadline(ms,NSEC_PER_MSEC,&end);
    for (unsigned poll=0; poll<ms+100; ++poll) {
        uint32_t value=rd(p,off);
        if (value==UINT32_MAX) return 0;
        if ((value&mask)==wanted) return 1;
        if (mach_absolute_time()>=end) return 0;
        p->pause(p->cookie);
    }
    return 0;
}
static int faults(struct csf_probe *p)
{
    uint32_t gpu=rd(p,0x20), mmu=rd(p,0x2000), mcu=rd(p,0x704);
    /* CSF MMU bits16..31 are AS request completion, not JM bus faults.
     * GPU bus faults arrive through GPU_IRQ_FAULT. See Panthor's
     * panthor_mmu_fault_mask() and the MT6895 MALI_USE_CSF IRQ paths. */
    if (gpu==UINT32_MAX || mmu==UINT32_MAX || mcu==UINT32_MAX ||
        (gpu&3) || (mmu&0xffffU) || mcu==3) {
        printf("YukinoXNU: GPU G3 fault GPU=%08x MMU=%08x MCU=%08x status=%08x addr=%llx AS0=%08x addr=%llx\n",
            gpu,mmu,mcu,rd(p,0x3c),(unsigned long long)rd64(p,0x40),
            rd(p,0x241c),(unsigned long long)rd64(p,0x2420));
        return 1;
    }
    return 0;
}
static int property(DTEntry node, const char *name, uint64_t *out, unsigned size)
{
    const void *value; unsigned bytes;
    if (SecureDTGetProperty(node,name,&value,&bytes)!=kSuccess || bytes!=size) return 0;
    memcpy(out,value,size); return 1;
}
static int owned(uint64_t base, uint64_t bytes, const uint64_t owner[2])
{
    return bytes && !(base&16383) && base>=owner[0] && base<=UINT64_MAX-bytes &&
        base+bytes<=owner[0]+owner[1] && base>=0x40000000ULL && base+bytes<=0x100000000ULL;
}
static int prepare(struct csf_probe *p)
{
    DTEntry node,ram; uint64_t h[6],owner[2];
    const void *value; unsigned bytes;
    if (SecureDTLookupEntry(NULL,"/yukino-gpu",&node)!=kSuccess ||
        !property(node,"csf-handoff",h,sizeof(h)) || !property(node,"owner-image",owner,sizeof(owner)) ||
        h[0]!=1 || h[2]!=PEARL_CSF_FW_BYTES || h[4]!=PEARL_CSF_POOL_BYTES ||
        h[5]!=0x59f1a1219975509dULL || !owner[1] || owner[0]>UINT64_MAX-owner[1] ||
        !owned(h[1],h[2],owner) || !owned(h[3],h[4],owner) ||
        (h[1]<h[3]+h[4] && h[3]<h[1]+h[2]) ||
        SecureDTLookupEntry(NULL,"/yukino-memory",&ram)!=kSuccess ||
        SecureDTGetProperty(ram,"usable-ranges",&value,&bytes)!=kSuccess ||
        !bytes || bytes%16 || bytes>160*16) return 0;
    for (unsigned i=0;i<bytes;i+=16) {
        uint64_t r[2]; memcpy(r,(const unsigned char *)value+i,16);
        if (!r[1] || r[0]>UINT64_MAX-r[1]) return 0;
        for (unsigned j=1;j<=3;j+=2)
            if (h[j]<r[0]+r[1] && r[0]<h[j]+h[j+1]) return 0;
    }
    /* Only the two validated LK-owned resources become CPU-visible. */
    const unsigned char *fw=(void *)ml_io_map_wcomb(h[1],h[2]);
    void *pool=(void *)ml_io_map_wcomb(h[3],h[4]);
    if (!fw || !pool) return 0;
    uint64_t hash=0xcbf29ce484222325ULL;
    for (unsigned i=0;i<h[2];++i) hash=(hash^fw[i])*0x100000001b3ULL;
    if (hash!=h[5]) return 0; /* Integrity cross-check, not authentication. */
    for (unsigned i=0;i<h[4];++i) if (((unsigned char *)pool)[i]) return 0;
    if (!pearl_csf_prepare(&p->plan,fw,(unsigned)h[2],pool,h[3],(unsigned)h[4])) return 0;
    barrier();
    printf("YukinoXNU: GPU G3 prepared FW=%llx pool=%llx bytes=%u pages=%u tables=%u traces=%u root=%llx (NC, owned)\n",
        (unsigned long long)h[1],(unsigned long long)h[3],p->plan.used,p->plan.pages,
        p->plan.tables,p->plan.traces,(unsigned long long)p->plan.root);
    return 1;
}
int pearl_csf_firmware(const unsigned char **firmware, unsigned *bytes)
{
    struct csf_probe view={0};DTEntry node;uint64_t h[6];
    if (!firmware || !bytes || !prepare(&view) ||
        SecureDTLookupEntry(NULL,"/yukino-gpu",&node)!=kSuccess ||
        !property(node,"csf-handoff",h,sizeof(h))) return 0;
    const unsigned char *data=(void *)ml_io_map_wcomb(h[1],h[2]);
    if (!data) return 0;
    *firmware=data;*bytes=(unsigned)h[2];return 1;
}
int pearl_csf_native_plan(struct pearl_csf_plan *out)
{
    struct csf_probe view={0};
    if (!out || !prepare(&view)) return 0;
    *out=view.plan;return 1;
}
static uint32_t load(const void *address)
{
    uint32_t value=*(volatile const uint32_t *)address; barrier(); return value;
}
static void store(void *address, uint32_t value)
{
    *(volatile uint32_t *)address=value; barrier();
}
static int capabilities(struct csf_probe *p, uint32_t *in, uint32_t *out)
{
    unsigned char *h=pearl_csf_address(&p->plan,0x04000000,36,0);
    if (!h) return 0;
    barrier();
    uint32_t version=load(h),groups=load(h+16),stride=load(h+20);
    *in=load(h+8); *out=load(h+12);
    printf("YukinoXNU: GPU G3 global version=%08x features=%08x input=%08x output=%08x groups=%u stride=%u\n",
        version,load(h+4),*in,*out,groups,stride);
    if (!version || version==UINT32_MAX || !groups || groups>16 || stride<64 ||
        (uint64_t)0x1000+groups*(uint64_t)stride>0x10000 || ((*in|*out)&4095) || *in==*out ||
        !pearl_csf_address(&p->plan,*in,4096,1) || !pearl_csf_address(&p->plan,*out,4096,0)) return 0;
    for (unsigned i=0;i<groups;++i) {
        unsigned char *g=pearl_csf_address(&p->plan,0x04001000+i*stride,stride,0);
        if (!g) return 0;
        uint32_t streams=load(g+20),ss=load(g+24);
        if (!streams || streams>32 || ss<12 || 64ULL+streams*(uint64_t)ss>stride) return 0;
    }
    return 1;
}
static int ping(struct csf_probe *p, uint32_t in, uint32_t out, unsigned round)
{
    unsigned char *input=pearl_csf_address(&p->plan,in,64,1);
    unsigned char *output=pearl_csf_address(&p->plan,out,64,0);
    if (!input || !output || !p->powered(p->cookie)) return 0;
    uint32_t wanted=(load(input)&~0x100U)|((load(output)^0x100U)&0x100U);
    store(input,wanted); store(input+4,load(input+4)|0x100U);
    if (!p->powered(p->cookie)) return 0;
    *(volatile uint32_t *)p->doorbell=1; barrier();
    uint64_t end; clock_interval_to_deadline(1000,NSEC_PER_MSEC,&end);
    for (unsigned poll=0;poll<1100;++poll) {
        if (faults(p)) return 0;
        uint32_t ack=load(output);
        if ((ack&0x100)==(wanted&0x100)) {
            printf("YukinoXNU: GPU G3 PING%u req=%08x ack=%08x PASS\n",round,wanted,ack);
            return wr(p,0x1004,0x80000000U);
        }
        if (mach_absolute_time()>=end) break;
        p->pause(p->cookie);
    }
    printf("YukinoXNU: GPU G3 PING%u timeout req=%08x ack=%08x\n",round,wanted,load(output));
    return 0;
}

#define QUEUE_USER 0x04400000U
#define QUEUE_SUSPEND 0x04500000U
#define QUEUE_SUSPEND_BYTES 0x100000U
#define QUEUE_RING 0x10000000U
#define QUEUE_RESULT 0x10004000U
#define SHADER_CODE 0x10010000U
#define SHADER_DESC 0x10014000U
#define SHADER_DATA 0x10018000U
#define SHADER_RING_START 72U
#define GRID_DATA 0x10020000U
#define GRID_RING_START (SHADER_RING_START+3*PEARL_COMPUTE_CS_BYTES)
#define CLEAR_DESC 0x10028000U
#define CLEAR_DATA 0x10030000U
#define CLEAR_RING_START (GRID_RING_START+sizeof(pearl_grid_cs))
#define CLEAR_SLOT_BYTES 32768U
#define CLEAR_DATA_BYTES (3U*CLEAR_SLOT_BYTES)

static int shader_prepare(struct csf_probe *p)
{
    struct csf_queue *q=&p->queue;
    uint64_t present=rd64(p,0x100),frequency=0;
    /* G610's legacy power registers, not v14's PWR_COMMAND block. Require
     * exclusive all-off ownership before firmware may manage shader power. */
    if (present!=0x00130013ULL || rd64(p,0x140) || rd64(p,0x200) ||
        rd64(p,0x150) || rd64(p,0x210) || rd64(p,0xe40) || rd64(p,0xf00)) return 0;
#if defined(__aarch64__)
    __asm__ volatile("mrs %0,cntfrq_el0":"=r"(frequency));
#else
    frequency=13000000; /* Host model only; device always reads CNTFRQ. */
#endif
    if (!frequency || frequency>UINT32_MAX) return 0;
    /* CSF1.1 timer uses SYSTEM_TIMESTAMP/1024. Match Panthor's rounded-up
     * timeout conversion, with300us hysteresis; never copy v14 NO_MODIFIER. */
    q->shader_timer=(unsigned)((frequency*300+1023999999ULL)/1024000000ULL);
    if (!q->shader_timer || q->shader_timer>=0x80000000U) return 0;
    q->shader_mask=present&(~present+1);
    if (!pearl_csf_add_region(&q->memory,SHADER_CODE,16384,5) ||
        !pearl_csf_add_region(&q->memory,SHADER_DESC,16384,1) ||
        !pearl_csf_add_region(&q->memory,SHADER_DATA,16384,3)) return 0;
    unsigned char *code=pearl_csf_address(&q->memory,SHADER_CODE,16384,0);
    unsigned char *desc=pearl_csf_address(&q->memory,SHADER_DESC,16384,0);
    unsigned char *data=pearl_csf_address(&q->memory,SHADER_DATA,16384,1);
    unsigned char *ring=pearl_csf_address(&q->memory,QUEUE_RING+SHADER_RING_START,sizeof(pearl_compute_cs),0);
    if (!code || !desc || !data || !ring) return 0;
    memcpy(code,pearl_compute_shader,sizeof(pearl_compute_shader));
    memcpy(desc,pearl_compute_spd,sizeof(pearl_compute_spd));
    memcpy(desc+64,pearl_compute_tsd,sizeof(pearl_compute_tsd));
    memset(data,0xa5,16384);
    for (unsigned i=0;i<3;++i) {
        uint64_t address=SHADER_DATA+i*128;
        memcpy(desc+256+i*64,&address,8);
        memcpy(desc+264+i*64,pearl_compute_operands[i],8);
    }
    memcpy(ring,pearl_compute_cs,sizeof(pearl_compute_cs));
    if (q->grid) {
        if (!pearl_csf_add_region(&q->memory,GRID_DATA,16384,3)) return 0;
        unsigned char *grid=pearl_csf_address(&q->memory,GRID_DATA,16384,1);
        unsigned char *commands=pearl_csf_address(&q->memory,QUEUE_RING+GRID_RING_START,sizeof(pearl_grid_cs),0);
        if (!grid || !commands) return 0;
        memcpy(code+256,pearl_compute_grid_shader,sizeof(pearl_compute_grid_shader));
        memcpy(desc+128,pearl_compute_grid_spd,sizeof(pearl_compute_grid_spd));
        memset(grid,0xa5,16384);memcpy(commands,pearl_grid_cs,sizeof(pearl_grid_cs));
        for (unsigned i=0;i<3;++i) {
            uint64_t address=GRID_DATA+i*4096;
            memcpy(desc+512+i*64,&address,8);
            memcpy(desc+520+i*64,&pearl_grid_cases[i][2],4);
        }
        printf("YukinoXNU: GPU G6 grid prepared RX=%08x output=%08x slots=3 shader=%u; gid from R60\n",
            SHADER_CODE+256,GRID_DATA,(unsigned)sizeof(pearl_compute_grid_shader));
    }
    if (q->clear) {
        if (!pearl_csf_add_region(&q->memory,CLEAR_DESC,16384,1) ||
            !pearl_csf_add_region(&q->memory,CLEAR_DATA,CLEAR_DATA_BYTES,3)) return 0;
        unsigned char *fb=pearl_csf_address(&q->memory,CLEAR_DESC,16384,0);
        unsigned char *surface=pearl_csf_address(&q->memory,CLEAR_DATA,CLEAR_DATA_BYTES,1);
        unsigned char *commands=pearl_csf_address(&q->memory,QUEUE_RING+CLEAR_RING_START,sizeof(pearl_clear_cs),0);
        if (!fb || !surface || !commands) return 0;
        for (unsigned i=0;i<3;++i) memcpy(fb+i*256,pearl_clear_fbd[i],sizeof(pearl_clear_fbd[i]));
        memcpy(fb+4096,pearl_clear_samples,sizeof(pearl_clear_samples));
        memset(surface,0xa5,CLEAR_DATA_BYTES);memcpy(commands,pearl_clear_cs,sizeof(pearl_clear_cs));
        printf("YukinoXNU: GPU G7 prepared 3 private linear RGBA8 targets; RUN_FRAGMENT clear, no display\n");
    }
    barrier();
    printf("YukinoXNU: GPU G5 prepared v10 RX=%08x RO-desc=%08x RW-output=%08x shader=%u CS=%u mask=%llx timer=%u CNTFRQ=%llu\n",
        SHADER_CODE,SHADER_DESC,SHADER_DATA,(unsigned)sizeof(pearl_compute_shader),
        PEARL_COMPUTE_CS_BYTES,(unsigned long long)q->shader_mask,q->shader_timer,(unsigned long long)frequency);
    return 1;
}

static int queue_prepare(struct csf_probe *p)
{
    struct csf_queue *q=&p->queue;
    if (!(rd(p,0x18)&2) || rd64(p,0x2440) || (rd(p,0x2470)&15)>1 ||
        !wait_bits(p,0x2468,1,0,100)) return 0;
    q->saved_attr=rd64(p,0x2448);
    if (!pearl_csf_add_region(&p->plan,QUEUE_USER,16384,3) ||
        !pearl_csf_add_region(&p->plan,QUEUE_SUSPEND,QUEUE_SUSPEND_BYTES,3)) return 0;
    unsigned split=(p->plan.used+16383)&~16383U;
    if (split>=p->plan.bytes || !pearl_csf_private_init(&q->memory,
        p->plan.pool+split,p->plan.pa+split,p->plan.bytes-split)) return 0;
    /* Seal the MCU allocator before assigning the remaining, disjoint slice
     * to the private AS1. Neither VM may map the other's backing pages. */
    p->plan.bytes=split;
    if (!pearl_csf_add_region(&q->memory,QUEUE_RING,16384,1) ||
        !pearl_csf_add_region(&q->memory,QUEUE_RESULT,16384,3)) return 0;
    uint64_t *ring=pearl_csf_address(&q->memory,QUEUE_RING,72,0);
    unsigned char *result=pearl_csf_address(&q->memory,QUEUE_RESULT,16384,1);
    if (!ring || !result) return 0;
    for (unsigned i=0;i<3;++i) {
        ring[i*3]=(1ULL<<56)|QUEUE_RESULT; /* MOVE r0:r1, result GPU VA */
        ring[i*3+1]=(2ULL<<56)|(2ULL<<48)|(0x50454131U+i); /* MOVE32 r2 */
        ring[i*3+2]=(0x26ULL<<56)|(2ULL<<32); /* SYNC_SET32 [r0:r1],r2 */
    }
    memset(result,0xa5,16384);
    store(result+4,0); /* Sync object's error word. No host result writes later. */
    if (q->compute && !shader_prepare(p)) return 0;
    q->doorbell=ml_io_map(0x13090000,0x1000); /* CSF user doorbell1 */
    barrier();
    printf("YukinoXNU: GPU G4 prepared AS0 user=%08x suspend=%08x/%x AS1 root=%llx ring=%08x result=%08x bytes=%u (NC, immutable)\n",
        QUEUE_USER,QUEUE_SUSPEND,QUEUE_SUSPEND_BYTES,(unsigned long long)q->memory.root,
        QUEUE_RING,QUEUE_RESULT,q->memory.used);
    return q->doorbell!=0;
}
static unsigned char *queue_word(struct csf_probe *p, uint32_t va, unsigned offset, int write)
{
    if ((uint64_t)va+offset+4>0x100000000ULL || ((va+offset)&3)) return NULL;
    return pearl_csf_address(&p->plan,va+offset,4,write);
}
static uint32_t queue_read(struct csf_probe *p, uint32_t va, unsigned offset)
{
    unsigned char *where=queue_word(p,va,offset,0);
    return where?load(where):UINT32_MAX;
}
static int queue_write(struct csf_probe *p, uint32_t va, unsigned offset, uint32_t value)
{
    unsigned char *where=queue_word(p,va,offset,1);
    if (!where) return 0;
    store(where,value);return 1;
}
static int queue_qword(struct csf_probe *p, uint32_t va, uint64_t value)
{
    return queue_write(p,va,0,(uint32_t)value) && queue_write(p,va,4,(uint32_t)(value>>32));
}
static uint64_t queue_extract(struct csf_probe *p)
{
    uint32_t lo=queue_read(p,QUEUE_USER+4096,0),hi=queue_read(p,QUEUE_USER+4096,4);
    return (uint64_t)hi<<32|lo;
}
static int shared_block(struct csf_probe *p, uint32_t va, unsigned bytes)
{
    /* Only the original firmware shared interface can supply control blocks,
     * never a newly allocated suspend, producer or private result page. */
    for (unsigned i=0;i<p->plan.regions;++i) {
        const struct pearl_csf_region *r=&p->plan.region[i];
        if (r->start==0x04000000 && (r->flags&(1U<<30)) && !(va&4095) &&
            va>=r->start && (uint64_t)va+bytes<=r->end) return 1;
    }
    return 0;
}
static int queue_interfaces(struct csf_probe *p, uint32_t in, uint32_t out)
{
    struct csf_queue *q=&p->queue;
    unsigned char *header=pearl_csf_address(&p->plan,0x04000000,36,0);
    unsigned char *g=pearl_csf_address(&p->plan,0x04001000,76,0);
    if (!header || !g || load(header)!=0x01010000U) return 0;
    q->gi=in;q->go=out;q->ci=load(g+4);q->co=load(g+8);q->si=load(g+0x44);q->so=load(g+0x48);
    uint32_t addresses[]={q->gi,q->go,q->ci,q->co,q->si,q->so};
    for (unsigned i=0;i<6;++i) {
        if (!shared_block(p,addresses[i],4096)) return 0;
        for (unsigned j=0;j<i;++j) if (addresses[i]==addresses[j]) return 0;
    }
    uint32_t features=load(g+0x40);
    /* CS feature bits16/17 advertise compute/fragment. Low bits hold
     * work-register count minus1, bits8..15 the scoreboard count. */
    if ((q->compute && (!(features&(1U<<16)) || (features&255)+1<43 || ((features>>8)&255)<2)) ||
        (q->clear && (!(features&(1U<<17)) || (features&255)+1<56))) return 0;
    unsigned suspend=load(g+12);
    if (!suspend || suspend>QUEUE_SUSPEND_BYTES ||
        (queue_read(p,q->co,0)&7) || (queue_read(p,q->so,0)&7) ||
        ((queue_read(p,q->si,0)^queue_read(p,q->so,0))&0xc0000000U)) return 0;
    printf("YukinoXNU: GPU G4 CSG0/CS0 input=%08x/%08x output=%08x/%08x suspend=%u features=%08x\n",
        q->ci,q->si,q->co,q->so,suspend,load(g+0x40));
    return 1;
}
static int queue_healthy(struct csf_probe *p)
{
    struct csf_queue *q=&p->queue;
    if (faults(p) || ((queue_read(p,q->gi,0)^queue_read(p,q->go,0))&(1U<<27)) ||
        ((queue_read(p,q->si,0)^queue_read(p,q->so,0))&0xc0000000U)) {
        printf("YukinoXNU: GPU G4 fault GLB=%08x CSG=%08x CS=%08x fault=%08x fatal=%08x AS1=%08x/%llx\n",
            queue_read(p,q->go,0),queue_read(p,q->co,0),queue_read(p,q->so,0),
            queue_read(p,q->so,0x80),queue_read(p,q->so,0x84),rd(p,0x245c),
            (unsigned long long)rd64(p,0x2460));
        return 0;
    }
    return 1;
}
static int global_ring(struct csf_probe *p)
{
    if (!p->powered(p->cookie)) return 0;
    *(volatile uint32_t *)p->doorbell=1;barrier();return 1;
}
static int queue_configure(struct csf_probe *p)
{
    struct csf_queue *q=&p->queue;
    uint32_t mask=q->compute?14U:6U, idle=1U<<10;
    uint32_t wanted=(queue_read(p,q->gi,0)&~(mask|idle))|
        ((queue_read(p,q->go,0)^mask)&mask);
    if (!queue_write(p,q->gi,0x18,(uint32_t)q->shader_mask) || !queue_write(p,q->gi,0x1c,0) ||
        (q->compute && !queue_write(p,q->gi,0x14,q->shader_timer)) ||
        !queue_write(p,q->gi,0x10,0xffffffffU) ||
        !queue_write(p,q->gi,4,queue_read(p,q->gi,4)|mask|(1U<<27)) ||
        !queue_write(p,q->gi,0,wanted) || !global_ring(p)) return 0;
    uint64_t end;clock_interval_to_deadline(1000,NSEC_PER_MSEC,&end);
    for (unsigned poll=0;poll<1100;++poll) {
        if (!queue_healthy(p)) return 0;
        if (!((queue_read(p,q->go,0)^wanted)&(mask|idle))) {
            if (q->compute) printf("YukinoXNU: GPU G5 firmware power/config ACK mask=%llx timer=%u req=%08x ack=%08x\n",
                (unsigned long long)q->shader_mask,q->shader_timer,wanted,queue_read(p,q->go,0));
            return 1;
        }
        if (mach_absolute_time()>=end) break;
        p->pause(p->cookie);
    }
    printf("YukinoXNU: GPU G4 global configuration timeout\n");return 0;
}
static int queue_ring(struct csf_probe *p, int stream, uint32_t *global, uint32_t *group)
{
    struct csf_queue *q=&p->queue;
    if (stream) {
        *group=(queue_read(p,q->ci,8)&~1U)|((queue_read(p,q->co,8)^1U)&1U);
        if (!queue_write(p,q->ci,8,*group)) return 0;
    }
    *global=(queue_read(p,q->gi,8)&~1U)|((queue_read(p,q->go,8)^1U)&1U);
    return queue_write(p,q->gi,8,*global) && global_ring(p);
}
static int queue_wait(struct csf_probe *p, uint32_t global, uint32_t group, unsigned state, int stream)
{
    struct csf_queue *q=&p->queue;
    uint64_t end;clock_interval_to_deadline(1000,NSEC_PER_MSEC,&end);
    for (unsigned poll=0;poll<1100;++poll) {
        if (!queue_healthy(p)) return 0;
        if (!((queue_read(p,q->go,8)^global)&1) &&
            (!stream || !((queue_read(p,q->co,8)^group)&1)) &&
            (queue_read(p,stream?q->so:q->co,0)&7)==state) return 1;
        if (mach_absolute_time()>=end) break;
        p->pause(p->cookie);
    }
    printf("YukinoXNU: GPU G4 %s state=%u timeout global=%08x group=%08x CSG=%08x CS=%08x\n",
        stream?"CS":"CSG",state,queue_read(p,q->go,8),queue_read(p,q->co,8),
        queue_read(p,q->co,0),queue_read(p,q->so,0));return 0;
}
static int queue_stop(struct csf_probe *p)
{
    struct csf_queue *q=&p->queue;uint32_t global=0,group=0;
    if (!q->touched) return 1;
    if (!queue_write(p,q->si,0,queue_read(p,q->si,0)&~7U) ||
        !queue_ring(p,1,&global,&group) || !queue_wait(p,global,group,0,1) ||
        !queue_write(p,q->ci,0,queue_read(p,q->ci,0)&~7U) ||
        !queue_ring(p,0,&global,&group) || !queue_wait(p,global,0,0,0)) return 0;
    q->touched=0;
    printf("YukinoXNU: GPU G4 CS0 STOP + CSG0 TERMINATE acknowledged\n");
    return wr(p,0x1004,1);
}

static void shader_diagnostics(struct csf_probe *p)
{
    printf("YukinoXNU: GPU G5 diag shader ready/trans=%llx/%llx tiler=%llx/%llx stack=%llx/%llx GPU=%08x JOB=%08x MMU=%08x CS=%08x fault=%08x fatal=%08x AS1=%08x/%llx\n",
        (unsigned long long)rd64(p,0x140),(unsigned long long)rd64(p,0x200),
        (unsigned long long)rd64(p,0x150),(unsigned long long)rd64(p,0x210),
        (unsigned long long)rd64(p,0xe40),(unsigned long long)rd64(p,0xf00),
        rd(p,0x20),rd(p,0x1000),rd(p,0x2000),queue_read(p,p->queue.so,0),
        queue_read(p,p->queue.so,0x80),queue_read(p,p->queue.so,0x84),rd(p,0x245c),
        (unsigned long long)rd64(p,0x2460));
}
static int shader_validate(struct csf_probe *p)
{
    const struct csf_queue *q=&p->queue;
    unsigned char *data=pearl_csf_address(&q->memory,SHADER_DATA,16384,0);
    if (!data || q->shader_completed!=3) return 0;
    for (unsigned i=0;i<16384;++i) {
        if (i<384 && (i%128)<4) continue;
        if (data[i]!=0xa5) {
            printf("YukinoXNU: GPU G5 output guard changed byte=%u\n",i);return 0;
        }
    }
    for (unsigned i=0;i<3;++i)
        if (load(data+i*128)!=pearl_compute_operands[i][0]+pearl_compute_operands[i][1]) return 0;
    return 1;
}
static int shader_run(struct csf_probe *p)
{
    struct csf_queue *q=&p->queue;
    unsigned char *data=pearl_csf_address(&q->memory,SHADER_DATA,16384,0);
    unsigned char *fence=pearl_csf_address(&q->memory,QUEUE_RESULT,16384,0);
    if (!data || !fence || q->completed!=3) return 0;
    for (unsigned i=0;i<3;++i) {
        uint64_t before=SHADER_RING_START+i*(uint64_t)PEARL_COMPUTE_CS_BYTES;
        uint64_t target=before+PEARL_COMPUTE_CS_BYTES;
        uint32_t expected=pearl_compute_operands[i][0]+pearl_compute_operands[i][1],marker=0x53484401U+i;
        if (queue_extract(p)!=before || !queue_qword(p,QUEUE_USER,target) || !p->powered(p->cookie)) return 0;
        *(volatile uint32_t *)q->doorbell=1;barrier();
        uint64_t end;clock_interval_to_deadline(3000,NSEC_PER_MSEC,&end);int complete=0;
        for (unsigned poll=0;poll<3100;++poll) {
            if (!queue_healthy(p)) break;
            if (load(data+i*128)==expected && load(fence)==marker && queue_extract(p)==target && !load(fence+4)) {
                complete=1;break;
            }
            if (mach_absolute_time()>=end) break;
            p->pause(p->cookie);
        }
        if (!complete) {
            printf("YukinoXNU: GPU G5 round=%u failed expected=%08x actual=%08x fence=%08x/%08x extract=%llu/%llu\n",
                i+1,expected,load(data+i*128),load(fence),marker,
                (unsigned long long)queue_extract(p),(unsigned long long)target);
            shader_diagnostics(p);return 0;
        }
        for (unsigned j=8;j<16384;++j) if (fence[j]!=0xa5) return 0;
        q->shader_completed=i+1;
        printf("YukinoXNU: GPU G5 round=%u ADD32=%08x+%08x expected=%08x actual=%08x fence=%08x extract=%llu PASS ready=%llx\n",
            i+1,pearl_compute_operands[i][0],pearl_compute_operands[i][1],expected,load(data+i*128),
            marker,(unsigned long long)target,(unsigned long long)rd64(p,0x140));
    }
    return shader_validate(p);
}
static int grid_validate(struct csf_probe *p,unsigned count)
{
    unsigned char *data=pearl_csf_address(&p->queue.memory,GRID_DATA,16384,0);
    if (!data || count>3) return 0;
    for (unsigned byte=0;byte<16384;++byte) {
        unsigned slot=byte/4096,index=(byte%4096)/4;
        if (slot<count && index<pearl_grid_cases[slot][0]*pearl_grid_cases[slot][1]) {
            if (!(byte&3) && load(data+byte)!=pearl_grid_cases[slot][2]+index) {
                printf("YukinoXNU: GPU G6 mismatch slot=%u gid=%u expected=%08x actual=%08x\n",
                    slot,index,pearl_grid_cases[slot][2]+index,load(data+byte));return 0;
            }
        } else if (data[byte]!=0xa5) {
            printf("YukinoXNU: GPU G6 guard changed byte=%u\n",byte);return 0;
        }
    }
    return 1;
}
static int grid_run(struct csf_probe *p)
{
    struct csf_queue *q=&p->queue;
    unsigned char *fence=pearl_csf_address(&q->memory,QUEUE_RESULT,16384,0);
    if (!fence || q->shader_completed!=3) return 0;
    for (unsigned i=0;i<3;++i) {
        uint64_t before=GRID_RING_START+i*(uint64_t)PEARL_COMPUTE_CS_BYTES;
        uint64_t target=before+PEARL_COMPUTE_CS_BYTES;uint32_t marker=0x47524931U+i;
        if (queue_extract(p)!=before || !queue_qword(p,QUEUE_USER,target) || !p->powered(p->cookie)) return 0;
        *(volatile uint32_t *)q->doorbell=1;barrier();
        uint64_t end;clock_interval_to_deadline(3000,NSEC_PER_MSEC,&end);int complete=0;
        for (unsigned poll=0;poll<3100;++poll) {
            if (!queue_healthy(p)) break;
            if (load(fence)==marker && !load(fence+4) && queue_extract(p)==target) {complete=1;break;}
            if (mach_absolute_time()>=end) break;
            p->pause(p->cookie);
        }
        if (!complete || !grid_validate(p,i+1) || !shader_validate(p)) {
            printf("YukinoXNU: GPU G6 round=%u incomplete fence=%08x/%08x extract=%llu/%llu\n",
                i+1,load(fence),marker,(unsigned long long)queue_extract(p),(unsigned long long)target);
            shader_diagnostics(p);return 0;
        }
        for (unsigned j=8;j<16384;++j) if (fence[j]!=0xa5) return 0;
        q->grid_completed=i+1;
        printf("YukinoXNU: GPU G6 round=%u local=%u groups=%u invocations=%u all-values+guards PASS fence=%08x extract=%llu\n",
            i+1,pearl_grid_cases[i][0],pearl_grid_cases[i][1],pearl_grid_cases[i][0]*pearl_grid_cases[i][1],
            marker,(unsigned long long)target);
    }
    return 1;
}
static int clear_validate(struct csf_probe *p,unsigned count)
{
    unsigned char *data=pearl_csf_address(&p->queue.memory,CLEAR_DATA,CLEAR_DATA_BYTES,0);
    if (!data || count>3) return 0;
    for (unsigned off=0;off<CLEAR_DATA_BYTES;++off) {
        unsigned slot=off/CLEAR_SLOT_BYTES,byte=off%CLEAR_SLOT_BYTES;
        const unsigned *c=pearl_clear_cases[slot];unsigned expected=0xa5;
        if (slot<count && byte>=256) {
            unsigned pos=byte-256,row=pos/c[2],col=pos%c[2];
            if (row<c[1] && col<c[0]*4) expected=(c[3]>>((col&3)*8))&255;
        }
        if (data[off]!=expected) {
            printf("YukinoXNU: GPU G7 mismatch slot=%u byte=%u expected=%02x actual=%02x\n",
                slot,byte,expected,data[off]);return 0;
        }
    }
    return 1;
}
static int clear_run(struct csf_probe *p)
{
    struct csf_queue *q=&p->queue;
    unsigned char *fence=pearl_csf_address(&q->memory,QUEUE_RESULT,16384,0);
    if (!fence || q->grid_completed!=3) return 0;
    for (unsigned i=0;i<3;++i) {
        uint64_t before=CLEAR_RING_START+i*(uint64_t)sizeof(pearl_clear_cs[0]);
        uint64_t target=before+sizeof(pearl_clear_cs[0]);uint32_t marker=0x434c5231U+i;
        if (queue_extract(p)!=before || !queue_qword(p,QUEUE_USER,target) || !p->powered(p->cookie)) return 0;
        *(volatile uint32_t *)q->doorbell=1;barrier();
        uint64_t end;clock_interval_to_deadline(3000,NSEC_PER_MSEC,&end);int complete=0;
        for (unsigned poll=0;poll<3100;++poll) {
            if (!queue_healthy(p)) break;
            if (load(fence)==marker && !load(fence+4) && queue_extract(p)==target) {complete=1;break;}
            if (mach_absolute_time()>=end) break;
            p->pause(p->cookie);
        }
        if (!complete || !clear_validate(p,i+1) || !grid_validate(p,3) || !shader_validate(p)) {
            printf("YukinoXNU: GPU G7 round=%u incomplete fence=%08x/%08x extract=%llu/%llu\n",
                i+1,load(fence),marker,(unsigned long long)queue_extract(p),(unsigned long long)target);
            shader_diagnostics(p);return 0;
        }
        for (unsigned j=8;j<16384;++j) if (fence[j]!=0xa5) return 0;
        q->clear_completed=i+1;
        printf("YukinoXNU: GPU G7 round=%u %ux%u stride=%u RGBA8=%08x all-pixels+padding+guards PASS fence=%08x extract=%llu\n",
            i+1,pearl_clear_cases[i][0],pearl_clear_cases[i][1],pearl_clear_cases[i][2],pearl_clear_cases[i][3],
            marker,(unsigned long long)target);
    }
    return 1;
}
static int shader_quiesce(struct csf_probe *p)
{
    if (!p->queue.compute) return 1;
    /* Queue terminated, MCU disabled and full cache flush confirmed. Initial
     * shader/tiler/stack state was all-off. Legacy host PWROFF is now safe;
     * never power down L2 while any dependency is ready or transitioning. */
    const unsigned ready[]={0x140,0x150},trans[]={0x200,0x210},off[]={0x1c0,0x1d0};
    const uint64_t present[]={0x00130013ULL,1};
    for (unsigned i=0;i<2;++i) {
        if (!wait_bits(p,trans[i],~0U,0,1000) || rd(p,trans[i]+4)) return 0;
        uint64_t live=rd64(p,ready[i]);
        if (live&~present[i]) return 0;
        if (live && (!wr64(p,off[i],live) || !wait_bits(p,ready[i],~0U,0,1000))) return 0;
        if (rd(p,ready[i]+4) || !wait_bits(p,trans[i],~0U,0,1000) || rd(p,trans[i]+4)) return 0;
    }
    if (!wait_bits(p,0xe40,~0U,0,1000) || rd(p,0xe44) ||
        !wait_bits(p,0xf00,~0U,0,1000) || rd(p,0xf04)) return 0;
    printf("YukinoXNU: GPU G5 shader/tiler/stack returned to initial all-off state\n");
    return 1;
}
static int queue_run(struct csf_probe *p, uint32_t in, uint32_t out)
{
    struct csf_queue *q=&p->queue;
    if (!queue_interfaces(p,in,out) || !queue_configure(p)) return 0;
    q->installed=1;
    if (!wr64(p,0x2470,0x41000006ULL) || !wr64(p,0x2440,q->memory.root) ||
        !wr64(p,0x2448,0x4c4c4c4c4c4c4c4cULL) || !wr(p,0x2458,1) ||
        !wait_bits(p,0x2468,1,0,100) || rd64(p,0x2440)!=q->memory.root ||
        rd64(p,0x2448)!=0x4c4c4c4c4c4c4c4cULL ||
        rd64(p,0x2470)!=0x41000006ULL || faults(p)) return 0;
    q->touched=1;
    if (!queue_write(p,q->si,0x10,QUEUE_RING) || !queue_write(p,q->si,0x14,0) ||
        !queue_write(p,q->si,0x18,16384) ||
        !queue_write(p,q->si,0x30,QUEUE_USER) || !queue_write(p,q->si,0x34,0) ||
        !queue_write(p,q->si,0x38,QUEUE_USER+4096) || !queue_write(p,q->si,0x3c,0) ||
        !queue_write(p,q->si,4,1U<<8) || !queue_write(p,q->si,0xc,0xffffffffU) ||
        !queue_write(p,q->si,0,(queue_read(p,q->si,0)&~7U)|1|(1U<<8)|(1U<<10))) return 0;
    for (unsigned off=0x18;off<=0x3c;off+=4) if (!queue_write(p,q->ci,off,0)) return 0;
    if (q->compute && (!queue_write(p,q->ci,0x20,(uint32_t)q->shader_mask) ||
        !queue_write(p,q->ci,0x34,q->clear?0x101:1) ||
        (q->clear && !queue_write(p,q->ci,0x28,(uint32_t)q->shader_mask)))) return 0;
    if (!queue_write(p,q->ci,0x40,QUEUE_SUSPEND) || !queue_write(p,q->ci,0x44,0) ||
        !queue_write(p,q->ci,0x48,0) || !queue_write(p,q->ci,0x4c,0) ||
        !queue_write(p,q->ci,0x50,1) || !queue_write(p,q->ci,4,0xffffffffU) ||
        !queue_write(p,q->ci,0,(queue_read(p,q->ci,0)&~7U)|1)) return 0;
    uint32_t global=0,group=0;
    if (!queue_ring(p,1,&global,&group) || !queue_wait(p,global,group,1,0) ||
        !queue_wait(p,global,group,1,1)) return 0;
    printf("YukinoXNU: GPU G4 CSG0/CS0 START acknowledged; AS1 doorbell1\n");
    unsigned char *result=pearl_csf_address(&q->memory,QUEUE_RESULT,16384,0);
    for (unsigned round=0;round<3;++round) {
        uint32_t expected=0x50454131U+round;uint64_t target=(round+1)*24ULL;
        if (queue_extract(p)!=round*24ULL || !queue_qword(p,QUEUE_USER,target) ||
            !p->powered(p->cookie)) return 0;
        *(volatile uint32_t *)q->doorbell=1;barrier();
        uint64_t end;clock_interval_to_deadline(1500,NSEC_PER_MSEC,&end);int complete=0;
        for (unsigned poll=0;poll<1600;++poll) {
            if (!queue_healthy(p)) return 0;
            if (load(result)==expected && queue_extract(p)==target) {complete=1;break;}
            if (mach_absolute_time()>=end) break;
            p->pause(p->cookie);
        }
        if (!complete || load(result+4)) {
            printf("YukinoXNU: GPU G4 round=%u incomplete expected=%08x actual=%08x extract=%llu\n",
                round+1,expected,load(result),(unsigned long long)queue_extract(p));return 0;
        }
        for (unsigned i=8;i<16384;++i) if (result[i]!=0xa5) {
            printf("YukinoXNU: GPU G4 result guard changed at=%u\n",i);return 0;
        }
        q->completed=round+1;
        printf("YukinoXNU: GPU G4 round=%u SYNC_SET32=%08x extract=%llu PASS\n",
            round+1,expected,(unsigned long long)target);
    }
    printf("YukinoXNU: GPU G4 command stream writeback PASS rounds=3; no shader dispatch\n");
    if (q->compute && !shader_run(p)) return 0;
    if (q->grid && !grid_run(p)) return 0;
    return q->clear?clear_run(p):1;
}
static int detach_as(struct csf_probe *p, unsigned as, uint64_t saved_attr)
{
    unsigned base=as*0x40;
    return wait_bits(p,0x2428+base,1,0,100) && wr64(p,0x2430+base,0x41000001ULL) &&
        wr64(p,0x2400+base,0) && wr(p,0x2418+base,1) && wait_bits(p,0x2428+base,1,0,100) &&
        !rd64(p,0x2400+base) && (rd(p,0x2430+base)&15)==1 && wr64(p,0x2408+base,saved_attr);
}

int pearl_csf_probe(unsigned level, int (*powered)(void *), void (*pause)(void *), void *cookie)
{
    struct csf_probe p={0};
    const uint64_t attr=0x4c4c4c4c4c4c4c4cULL, cfg=0x41000006ULL;
    int l2=0, as=0, mcu=0, pass=0;
    p.powered=powered; p.pause=pause; p.cookie=cookie;
    p.queue.compute=level>=6;
    p.queue.grid=level>=7;
    p.queue.clear=level>=8;
    if (!powered(cookie) || !prepare(&p)) {
        printf("YukinoXNU: GPU G3 owned firmware/pool validation failed; no MCU/AS writes\n"); return 0;
    }
    p.gpu=ml_io_map(0x13000000,0x4000);
    p.doorbell=ml_io_map(0x13080000,0x1000);
    if (!p.gpu || !p.doorbell || !powered(cookie)) return 0;
    if (rd(&p,0)!=0xa8670004U || rd(&p,0x14)!=0x2830 || !(rd(&p,0x18)&1) ||
        rd(&p,0x700) || rd(&p,0x704) || rd64(&p,0x2400) || (rd(&p,0x2430)&15)>1 ||
        rd(&p,0x1000) || rd(&p,0x2000) || rd(&p,0x160) || rd(&p,0x164) ||
        rd(&p,0x304)!=31 || faults(&p) || !wait_bits(&p,0x2428,1,0,100)) {
        printf("YukinoXNU: GPU G3 ID/AS0/MCU/IRQ/NC ownership gate rejected\n"); return 0;
    }
    uint64_t saved_attr=rd64(&p,0x2408);
    uint32_t gpu_mask=rd(&p,0x28),job_mask=rd(&p,0x1008),mmu_mask=rd(&p,0x2008);
    if (level>=5 && !queue_prepare(&p)) {
        printf("YukinoXNU: GPU G4 private AS1/producer/suspend preparation rejected\n");return 0;
    }
    if (!wr(&p,0x28,0) || !wr(&p,0x1008,0) || !wr(&p,0x2008,0)) return -1;
    l2=1;
    if (!wr(&p,0x1a0,1) || !wait_bits(&p,0x160,1,1,100) || !wait_bits(&p,0x220,1,0,100)) goto cleanup;
    as=1;
    if (!wr64(&p,0x2430,cfg) || !wr64(&p,0x2400,p.plan.root) || !wr64(&p,0x2408,attr) ||
        !wr(&p,0x2418,1) || !wait_bits(&p,0x2428,1,0,100) ||
        rd64(&p,0x2400)!=p.plan.root || rd64(&p,0x2408)!=attr || rd64(&p,0x2430)!=cfg || faults(&p)) goto cleanup;
    printf("YukinoXNU: GPU G3 AS0 installed root=%llx MEMATTR=%llx TRANSCFG=%llx\n",
        (unsigned long long)p.plan.root,(unsigned long long)attr,(unsigned long long)cfg);
    mcu=1;
    if (!wr(&p,0x700,2)) goto retain;
    {
        uint64_t end; clock_interval_to_deadline(3000,NSEC_PER_MSEC,&end);
        int boot=0;
        for (unsigned poll=0;poll<3100;++poll) {
            if (faults(&p)) break;
            if (rd(&p,0x1000)&0x80000000U) {boot=1;break;}
            if (mach_absolute_time()>=end) break;
            pause(cookie);
        }
        if (!boot) {
            printf("YukinoXNU: GPU G3 MCU boot timeout/fault state=%08x job=%08x\n",rd(&p,0x704),rd(&p,0x1000));
            goto cleanup;
        }
        uint32_t in,out;
        if (!wr(&p,0x1004,0x80000000U) || !capabilities(&p,&in,&out) ||
            !ping(&p,in,out,1) || !ping(&p,in,out,2)) goto cleanup;
        pass=1;
        printf("YukinoXNU: GPU G3 firmware boot + capabilities + two PINGs PASS; no shader jobs\n");
        if (level>=5) pass=queue_run(&p,in,out);
    }
cleanup:
    if (level>=5 && !queue_stop(&p)) goto retain;
    if (mcu && (!wr(&p,0x700,0) || !wait_bits(&p,0x704,~0U,0,1000))) goto retain;
    if (as) {
        if (!wr(&p,0x24,1U<<17) || !wr(&p,0x30,0x23304) ||
            !wait_bits(&p,0x20,1U<<17,1U<<17,1000) || !wr(&p,0x24,1U<<17)) goto retain;
        if (!shader_quiesce(&p)) {shader_diagnostics(&p);goto retain;}
        if (p.queue.compute && pass) {
            pass=shader_validate(&p);
            printf("YukinoXNU: GPU G5 shader arithmetic post-stop/full-flush %s cases=%u/3\n",
                pass?"PASS":"FAIL",p.queue.shader_completed);
            if (p.queue.grid) {
                pass=pass && p.queue.grid_completed==3 && grid_validate(&p,3);
                printf("YukinoXNU: GPU G6 grid post-stop/full-flush %s cases=%u/3\n",pass?"PASS":"FAIL",p.queue.grid_completed);
            }
        }
        if (p.queue.clear && pass) {
            pass=p.queue.clear_completed==3 && clear_validate(&p,3);
            printf("YukinoXNU: GPU G7 clear post-stop/full-flush %s cases=%u/3\n",pass?"PASS":"FAIL",p.queue.clear_completed);
        }
        if (p.queue.installed && !detach_as(&p,1,p.queue.saved_attr)) goto retain;
        if (!detach_as(&p,0,saved_attr)) goto retain;
    }
    if (l2 && (!wait_bits(&p,0x220,1,0,100) || !wr(&p,0x1e0,1) ||
        !wait_bits(&p,0x160,1,0,100) || !wait_bits(&p,0x220,1,0,100))) goto retain;
    if (!wr(&p,0x1004,0x80000000U) || !wr(&p,0x2004,p.queue.installed?3:1) ||
        !wr(&p,0x28,gpu_mask) || !wr(&p,0x1008,job_mask) || !wr(&p,0x2008,mmu_mask)) goto retain;
    printf("YukinoXNU: GPU G3 cleanup MCU=disabled AS0=unmapped L2=off; owned pool retained\n");
    if (p.queue.installed) printf("YukinoXNU: GPU G4 cleanup AS1=unmapped completed=%u\n",p.queue.completed);
    return pass;
retain:
    printf("YukinoXNU: GPU G3 cleanup/power uncertain; DMA pool and GPUEB reference retained until reboot\n");
    return -1;
}
