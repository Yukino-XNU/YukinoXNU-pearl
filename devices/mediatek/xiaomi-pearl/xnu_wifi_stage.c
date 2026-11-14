/* SPDX-License-Identifier: MIT */
/* W4: mount-independent, bounded firmware staging into LK-owned EMI. The
 * WFSYS power owner supplies a live reset/clock/protection gate. No CPU is
 * released and no interrupt/ring, EMI remap, RF or calibration state changed. */
#include <lk/pearl_wifi_stage.h>
#include <libkern/libkern.h>
#include <libkern/crypto/sha2.h>
#include <pexpert/device_tree.h>
#include <lk/pearl_wifi_checkpoint.h>
#include <vm/memory_types.h>
extern vm_offset_t ml_io_map_unmappable(vm_offset_t,vm_size_t,unsigned int);
extern void ml_io_unmap(vm_offset_t,vm_size_t);
/* Pearl uses16KiB CPU pages. Keep at most one destination page mapped,
 * separate from the source image, and release both on every return path. */
#define WIFI_MAP_PAGE 16384U
struct stage_context {
    struct lk_memory_map map;
    struct pearl_wifi_memory memory;
    void *owner;
    int (*gate)(void *);
    volatile unsigned char *emi;
    lk_u32 window_offset;
    int verified;
    lk_u64 source_base;
    lk_u32 source_bytes,ram_offset;
    struct lk_wifi_image ram;
};
static struct stage_context context;
int pearl_wifi_stage_firmware(void *,int (*)(void *));
lk_u64 pearl_wifi_staged_emi_base(void *);
lk_u64 pearl_wifi_staged_emi_base(void *owner)
{
    return context.verified && context.owner==owner && context.gate &&
        context.gate(owner)?context.memory.emi.base:0;
}
/* The DMA and RAM accessors are consumed by the ROM extension, which runs
 * after the WFSYS CPU is released; the reset-held ready gate used at staging
 * time no longer applies there. Ownership plus the ROM's live gate (checked
 * before entering the extension and before every I/O) protect these paths. */
int pearl_wifi_staged_dma(void *owner,lk_u64 *base,lk_u32 *size)
{
    if(!context.verified||context.owner!=owner||
       !base||!size||!context.memory.dma.base||!context.memory.dma.size)return -1;
    *base=context.memory.dma.base;*size=(lk_u32)context.memory.dma.size;return 0;
}
int pearl_wifi_staged_ram(void *owner,lk_u64 *source,lk_u32 *source_size,
                          struct lk_wifi_image *ram,lk_u32 *ram_offset)
{
    if(!context.verified||context.owner!=owner||
       !source||!source_size||!ram||!ram_offset||!context.source_bytes)return -1;
    *source=context.source_base;*source_size=context.source_bytes;
    *ram=context.ram;*ram_offset=context.ram_offset;return 0;
}
static int checkpoint(const char *phase)
{
    char line[160];snprintf(line,sizeof(line),"YukinoXNU: WiFi W4 phase=%s\n",phase);
    printf("%s",line);return pearl_usb_log_checkpoint_line(line);
}
static int property(DTEntry node,const char *name,void *out,unsigned expected)
{
    const void *value;unsigned bytes;
    if(SecureDTGetProperty(node,name,&value,&bytes)!=kSuccess||bytes!=expected)return -1;
    memcpy(out,value,bytes);return 0;
}
static int ranges(DTEntry node,const char *name,struct lk_memory_range *out,
                  unsigned capacity,lk_u32 *count)
{
    const void *value;unsigned bytes;
    if(SecureDTGetProperty(node,name,&value,&bytes)!=kSuccess||!bytes||
       bytes%sizeof(*out)||bytes/sizeof(*out)>capacity)return -1;
    *count=bytes/sizeof(*out);memcpy(out,value,bytes);
    for(unsigned i=0;i<*count;++i)if(!lk_memory_range_contains(&out[i],&out[i]))return -1;
    return 0;
}
static int owned(const struct lk_memory_map *map,const struct lk_memory_range *r)
{
    unsigned bank=0,reserved=0;
    for(unsigned i=0;i<map->bank_count;++i)bank|=lk_memory_range_contains(&map->banks[i],r);
    for(unsigned i=0;i<map->reserved_count;++i)reserved|=lk_memory_range_contains(&map->reserved[i],r);
    if(!bank||!reserved)return 0;
    for(unsigned i=0;i<map->usable_count;++i){const struct lk_memory_range *u=&map->usable[i];
        if(r->base<u->base+u->size&&u->base<r->base+r->size)return 0;}
    return 1;
}
static int hash(void *unused,const void *data,lk_u32 bytes,const unsigned char expected[32])
{
    (void)unused;unsigned char digest[32];SHA256_CTX state;
    SHA256_Init(&state);SHA256_Update(&state,data,bytes);SHA256_Final(digest,&state);
    return memcmp(digest,expected,32)?-1:0;
}
static int ready(void *arg)
{struct stage_context *c=arg;return c->gate(c->owner);}
static void barrier(void)
{
#if defined(__aarch64__)
    __asm__ volatile("dsb sy":::"memory");
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}
static int window(struct stage_context *c,lk_u32 offset,unsigned n)
{
    lk_u32 page=offset&~(WIFI_MAP_PAGE-1);
    if(!n||offset>c->memory.emi.size||n>c->memory.emi.size-offset||
       n>WIFI_MAP_PAGE-(offset-page)||page>c->memory.emi.size||
       WIFI_MAP_PAGE>c->memory.emi.size-page)return -1;
    if(c->emi && c->window_offset!=page){
        ml_io_unmap((vm_offset_t)c->emi,WIFI_MAP_PAGE);c->emi=NULL;
    }
    if(!c->emi){
        c->emi=(volatile unsigned char *)ml_io_map_unmappable(c->memory.emi.base+page,WIFI_MAP_PAGE,VM_WIMG_IO);
        if(!c->emi)return -1;
        c->window_offset=page;
    }
    return ready(c)?0:-1;
}
static int write_emi(void *arg,lk_u32 offset,const unsigned char *data,unsigned n)
{
    struct stage_context *c=arg;
    if(window(c,offset,n))return -1;
    for(unsigned i=0;i<n;++i)c->emi[offset-c->window_offset+i]=data[i];
    barrier();return 0;
}
static int read_emi(void *arg,lk_u32 offset,unsigned char *data,unsigned n)
{
    struct stage_context *c=arg;
    if(window(c,offset,n))return -1;
    barrier();for(unsigned i=0;i<n;++i)data[i]=c->emi[offset-c->window_offset+i];return 0;
}
int pearl_wifi_stage_firmware(void *owner,int (*gate)(void *))
{
    context.verified=0;
    if(checkpoint("ownership-validation"))return 0;
    DTEntry node,kernel;struct stage_context *c=&context;
    char compatible[sizeof("xiaomi,pearl-wifi-emi-v1")];lk_u64 r[9],image[2],file[2];
    const void *native_usable;unsigned native_bytes;
    if(!gate||!gate(owner)||SecureDTLookupEntry(NULL,"/yukino-wifi-memory",&node)!=kSuccess||
       property(node,"compatible",compatible,sizeof(compatible))||
       memcmp(compatible,"xiaomi,pearl-wifi-emi-v1",sizeof(compatible))||
       property(node,"ranges",r,sizeof(r))||r[0]!=1||
       property(node,"owner-image",image,sizeof(image))||property(node,"firmware",file,sizeof(file))||
       ranges(node,"ram-banks",c->map.banks,LK_MEMORY_MAX_BANKS,&c->map.bank_count)||
       ranges(node,"reserved-ranges",c->map.reserved,LK_MEMORY_MAX_RESERVED,&c->map.reserved_count)||
       ranges(node,"usable-ranges",c->map.usable,LK_MEMORY_MAX_USABLE,&c->map.usable_count)){
        printf("YukinoXNU: WiFi W4 missing/invalid current-boot ownership handoff; no EMI writes\n");return 0;}
    c->memory=(struct pearl_wifi_memory){{r[1],r[2]},{r[3],r[4]},{r[5],r[6]},{r[7],r[8]}};
    struct lk_memory_range bundle={file[0],file[1]},container={image[0],image[1]};
    if(pearl_wifi_memory_owned(&c->map,&c->memory)||file[1]<128||file[1]>2*1024*1024||
       !lk_memory_range_contains(&container,&bundle)||!owned(&c->map,&container)||
       (container.base<c->memory.reservation.base+c->memory.reservation.size &&
        c->memory.reservation.base<container.base+container.size)||
       (container.base<c->memory.dma.base+c->memory.dma.size &&
        c->memory.dma.base<container.base+container.size)||
       SecureDTLookupEntry(NULL,"/yukino-memory",&kernel)!=kSuccess||
       SecureDTGetProperty(kernel,"usable-ranges",&native_usable,&native_bytes)!=kSuccess||
       !native_bytes||native_bytes%16||native_bytes/16>LK_MEMORY_MAX_USABLE){
        printf("YukinoXNU: WiFi W4 exclusion/bundle ownership rejected; no EMI writes\n");return 0;}
    for(unsigned i=0;i<native_bytes/16;++i){struct lk_memory_range u;unsigned covered=0;
        memcpy(&u,(const unsigned char *)native_usable+i*16,16);
        for(unsigned j=0;j<c->map.usable_count;++j)covered|=lk_memory_range_contains(&c->map.usable[j],&u);
        if(!covered){printf("YukinoXNU: WiFi W4 kernel usable-ranges mismatch; no EMI writes\n");return 0;}}
    printf("YukinoXNU: WiFi W4 owned EMI=%llx/%llx SCP=%llx/%llx DMA=%llx/%llx; LK/XNU exclusions validated\n",
        (unsigned long long)c->memory.emi.base,(unsigned long long)c->memory.emi.size,
        (unsigned long long)c->memory.scp.base,(unsigned long long)c->memory.scp.size,
        (unsigned long long)c->memory.dma.base,(unsigned long long)c->memory.dma.size);
    /* ml_io_map uses a shared, permanent8MiB io_submap. Even this source
     * plus the old7.875MiB whole-EMI mapping cannot fit. Use kernel_map via
     * the paired unmappable API, with aligned envelopes for exact unmap. */
    lk_u64 source_base=file[0]&~((lk_u64)WIFI_MAP_PAGE-1);
    vm_size_t source_size=(file[0]-source_base+file[1]+WIFI_MAP_PAGE-1)&~((lk_u64)WIFI_MAP_PAGE-1);
    struct lk_memory_range envelope={source_base,source_size};
    if(!lk_memory_range_contains(&container,&envelope))return 0;
    struct pearl_wifi_files files;struct pearl_wifi_emi_plan plan;
    printf("YukinoXNU: WiFi W4 phase=pinned-firmware-hash source=%llx/%llx\n",
        (unsigned long long)file[0],(unsigned long long)file[1]);
    if(checkpoint("pinned-firmware-hash"))return 0;
    vm_offset_t source=ml_io_map_unmappable(source_base,source_size,VM_WIMG_IO);
    if(!source)return 0;
    int pass=0;
    const void *bytes=(const void *)(source+(vm_offset_t)(file[0]-source_base));
    if(pearl_wifi_files_open(bytes,file[1],hash,NULL,&files)||
       pearl_wifi_emi_prepare(files.rom,files.rom_bytes,files.ram,files.ram_bytes,(lk_u32)c->memory.emi.size,&plan)){
        printf("YukinoXNU: WiFi W4 pinned firmware/hash/plan rejected; no EMI writes\n");goto out;}
    if(!gate(owner))goto out;
    printf("YukinoXNU: WiFi W4 phase=emi-window-copy source-map=%lu window=%u\n",(unsigned long)source_size,WIFI_MAP_PAGE);
    if(checkpoint("emi-window-copy"))goto out;
    c->emi=NULL;c->window_offset=0;
    c->owner=owner;c->gate=gate;
    struct pearl_wifi_stage_io io={c,ready,write_emi,read_emi};struct pearl_wifi_stage_result result={0};
    int error=pearl_wifi_emi_stage(&plan,&c->memory,&c->map,&io,&result);
    char result_line[192];
    snprintf(result_line,sizeof(result_line),"YukinoXNU: WiFi W4 firmware staging rc=%d segments=%u bytes=%u failed=%u/%x CPU-reset-held=%u; ROM not started\n",
        error,result.segments,result.bytes,result.failed_segment,result.failed_offset,gate(owner));
    printf("%s",result_line);(void)pearl_usb_log_checkpoint_line(result_line);
    pass=error?0:1;
    if(pass){
        c->source_base=source_base;
        c->source_bytes=(lk_u32)source_size;
        c->ram_offset=(lk_u32)((const unsigned char *)files.ram-(const unsigned char *)source);
        c->ram=plan.ram;
    }
out:
    if(c->emi){ml_io_unmap((vm_offset_t)c->emi,WIFI_MAP_PAGE);c->emi=NULL;}
    ml_io_unmap(source,source_size);
    c->verified=pass && gate(owner);
    return pass;
}
