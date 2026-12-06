/* Native XNU BSD block adapter. Protocol engines remain in their own modules. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/buf.h>
#include <sys/conf.h>
#include <sys/disk.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <sys/namei.h>
#include <sys/mount_internal.h>
#include <miscfs/devfs/devfs.h>
#include <kern/locks.h>
#include <kern/clock.h>
#include <vm/pmap.h>
#include <vm/vm_kern.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <libkern/libkern.h>
#include <lk/virtio_block.h>
#include <lk/ufs.h>
#include <lk/block_cache.h>
#include <lk/xnu_storage.h>
#include <arm/caches_internal.h>

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern ppnum_t pmap_find_phys(pmap_t, addr64_t);
void yukino_storage_probe(void);
int yukino_storage_rootdev(dev_t *);

static struct {
    vm_offset_t regs, allocation;
    vm_offset_t read_cache_memory;
    struct lk_block_cache read_cache;
    struct lk_virtio_block virtio;
    struct lk_ufs_host ufs;
    struct lk_ufs_device_info ufs_info;
    struct lk_ufs_device units[8];
    struct lk_block source;
    lk_u64 partition_first;
    struct lk_block disk;
    lk_u64 data_first;
    struct lk_block data_disk;
    uint32_t sector, data_sector;
    int bmajor, cmajor, data_bmajor, data_cmajor, initialized, error, root_rw, statistics;
    uint64_t io_bytes[2], io_us[2], io_calls[2], io_errors, queue_us, next_sample;
    dev_t device, data_device;
    _Alignas(64) unsigned char scratch[8192];
} storage;
static LCK_GRP_DECLARE(storage_group,"yukino-storage");
static LCK_MTX_DECLARE(storage_lock,&storage_group);

int yukino_storage_partition_open(const char *name,struct lk_native_partition *out)
{
    if(!name || !out)return LK_BLOCK_INVALID;
    *out=(struct lk_native_partition){0};
    lck_mtx_lock(&storage_lock);
    int e=LK_BLOCK_NOT_FOUND;
    if(storage.initialized && !storage.error && storage.source.read){
        struct lk_gpt_partition p;
        e=lk_gpt_find(&storage.source,name,storage.scratch,sizeof(storage.scratch),&p);
        if(!e){
            if(!p.count || p.first>storage.source.count || p.count>storage.source.count-p.first ||
               p.count>~(lk_u64)0/storage.source.size)e=LK_BLOCK_INVALID;
            else *out=(struct lk_native_partition){p.first,p.count,p.count*storage.source.size,storage.source.size};
        }
    }
    lck_mtx_unlock(&storage_lock);return e;
}
int yukino_storage_partition_open_index(unsigned index,struct lk_native_partition *out)
{
    if(!out)return LK_BLOCK_INVALID;
    *out=(struct lk_native_partition){0};
    lck_mtx_lock(&storage_lock);
    int e=LK_BLOCK_NOT_FOUND;
    if(storage.initialized && !storage.error && storage.source.read){
        struct lk_gpt_partition p;
        e=lk_gpt_find_index(&storage.source,index,storage.scratch,sizeof(storage.scratch),&p);
        if(!e){
            if(!p.count || p.first>storage.source.count || p.count>storage.source.count-p.first ||
               p.count>~(lk_u64)0/storage.source.size)e=LK_BLOCK_INVALID;
            else *out=(struct lk_native_partition){p.first,p.count,p.count*storage.source.size,storage.source.size};
        }
    }
    lck_mtx_unlock(&storage_lock);return e;
}
int yukino_storage_partition_read(void *context,lk_u64 offset,unsigned bytes,void *out)
{
    const struct lk_native_partition *p=context;
    if(!p || !out || !bytes || bytes>65536 || offset>p->bytes || bytes>p->bytes-offset)return LK_BLOCK_INVALID;
    lck_mtx_lock(&storage_lock);
    int e=LK_BLOCK_INVALID;
    if(storage.initialized && !storage.error && storage.source.read && p->block_size==storage.source.size &&
       p->count && p->first<=storage.source.count && p->count<=storage.source.count-p->first &&
       p->count<=~(lk_u64)0/p->block_size && p->bytes==p->count*p->block_size &&
       p->first<=~(lk_u64)0/p->block_size && offset<=~(lk_u64)0-p->first*p->block_size)
        e=lk_block_read_bytes(&storage.source,p->first*p->block_size+offset,bytes,out,storage.scratch,sizeof(storage.scratch));
    lck_mtx_unlock(&storage_lock);return e;
}

static int native_error(int error)
{
    switch (error) {
    case 0: return 0;
    case LK_BLOCK_INVALID: return EINVAL;
    case LK_BLOCK_TIMEOUT: return ETIMEDOUT;
    case LK_BLOCK_UNSUPPORTED: return ENOTSUP;
    case LK_BLOCK_BUSY: return EBUSY;
    case LK_BLOCK_READ_ONLY: return EROFS;
    case LK_BLOCK_NOT_FOUND: return ENOENT;
    default: return EIO;
    }
}
static uint32_t mmio_read(void *context, uint32_t offset)
{ (void)context; return *(volatile uint32_t *)(storage.regs+offset); }
static void mmio_write(void *context, uint32_t offset, uint32_t value)
{
    (void)context;
    __asm__ volatile("dmb oshst" ::: "memory");
    *(volatile uint32_t *)(storage.regs+offset)=value;
    __asm__ volatile("dsb osh" ::: "memory");
}
static lk_u64 time_us(void *context)
{
    (void)context;
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time(),&ns);
    return ns/1000;
}
static void coherent_sync(void *context, lk_u32 offset, lk_u32 size, int cpu)
{
    (void)context; (void)offset; (void)size; (void)cpu;
    /* QEMU virtio DMA is coherent; never used for a physical UFS controller. */
    __asm__ volatile("dsb sy" ::: "memory");
}
static void ufs_sync(void *context, lk_u32 offset, lk_u32 size, int cpu)
{
    (void)context;
    if(offset>LK_UFS_DMA_BYTES || size>LK_UFS_DMA_BYTES-offset)
        panic("YukinoXNU: UFS cache range outside owned allocation");
    /* The whole allocation, including partial edge cache lines, is exclusively
     * owned by this serialized queue. CPU never writes it while DMA runs.
     * Publish CPU writes with CVAC; after completion discard stale CPU lines
     * with IVAC. CIVAC after device writes needlessly writes back old data. */
    uint64_t ctr=__builtin_arm_rsr64("CTR_EL0");
    uintptr_t line=4ULL<<((ctr>>16)&15),begin=(storage.allocation+offset)&~(line-1);
    uintptr_t end=storage.allocation+offset+size;
    for(uintptr_t at=begin;size && at<end;at+=line){
        if(cpu)__asm__ volatile("dc ivac, %0" :: "r"(at):"memory");
        else __asm__ volatile("dc cvac, %0" :: "r"(at):"memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}
static lk_u64 direct_physical(void *context,const void *buffer)
{
    (void)context;vm_offset_t address=(vm_offset_t)buffer;
    ppnum_t page=pmap_find_phys(kernel_pmap,address);
    return page ? ptoa_64(page)+(address&PAGE_MASK):0;
}
static void direct_sync(void *context,void *buffer,lk_u32 size,int cpu)
{
    (void)context;
    uintptr_t line=4ULL<<((__builtin_arm_rsr64("CTR_EL0")>>16)&15);
    uintptr_t begin=(uintptr_t)buffer,end=begin+size;
    /* Planner accepts only fully owned edge lines. BSD owns the pinned
     * buffer pages through biodone; buf_map supplies their kernel VA. No bounce copy or speculative unaligned DMA. */
    for(uintptr_t at=begin;at<end;at+=line){
        if(cpu)__asm__ volatile("dc ivac, %0" :: "r"(at):"memory");
        else __asm__ volatile("dc cvac, %0" :: "r"(at):"memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}
static int partition_read(void *context,lk_u64 lba,lk_u32 count,void *out)
{
    (void)context;
    if (lba>storage.disk.count || count>storage.disk.count-lba) return LK_BLOCK_INVALID;
    return storage.source.read(storage.source.context,storage.partition_first+lba,count,out);
}
static int partition_write(void *context,lk_u64 lba,lk_u32 count,const void *input)
{
    (void)context;
    if(!storage.source.write)return LK_BLOCK_READ_ONLY;
    if(lba>storage.disk.count || count>storage.disk.count-lba)return LK_BLOCK_INVALID;
    return storage.source.write(storage.source.context,storage.partition_first+lba,count,input);
}
static int data_partition_read(void *context,lk_u64 lba,lk_u32 count,void *out)
{
    (void)context;
    if(!storage.data_disk.count || lba>storage.data_disk.count ||
       count>storage.data_disk.count-lba) return LK_BLOCK_INVALID;
    return storage.source.read(storage.source.context,storage.data_first+lba,count,out);
}
static int data_partition_write(void *context,lk_u64 lba,lk_u32 count,const void *input)
{
    (void)context;
    if(!storage.source.write)return LK_BLOCK_READ_ONLY;
    if(!storage.data_disk.count || lba>storage.data_disk.count ||
       count>storage.data_disk.count-lba)return LK_BLOCK_INVALID;
    return storage.source.write(storage.source.context,storage.data_first+lba,count,input);
}
int
yukino_storage_capacity(lk_u64 *out)
{
	if (!out || !storage.initialized || storage.error || !storage.disk.count)
		return ENXIO;
	*out = storage.disk.count * storage.disk.size;
	return 0;
}

int
yukino_storage_raw_read(lk_u64 offset, void *data, lk_u32 length)
{
	lk_u64 total;
	int error;

	if (!data || !length || !storage.initialized || storage.error)
		return LK_BLOCK_READ_ONLY;
	total = storage.disk.count * storage.disk.size;
	if (offset > total || length > total - offset)
		return LK_BLOCK_INVALID;
	lck_mtx_lock(&storage_lock);
	error = lk_block_read_bytes(&storage.disk, offset, length, data,
	    storage.scratch, sizeof(storage.scratch));
	lck_mtx_unlock(&storage_lock);
	return error;
}

int
yukino_storage_raw_write(lk_u64 offset, const void *data, lk_u32 length)
{
	lk_u64 total;
	int error;

	if (!data || !length || !storage.initialized || storage.error ||
	    !storage.disk.write)
		return LK_BLOCK_READ_ONLY;
	total = storage.disk.count * storage.disk.size;
	if (offset > total || length > total - offset)
		return LK_BLOCK_INVALID;
	lck_mtx_lock(&storage_lock);
	error = lk_block_write_bytes(&storage.disk, offset, length, data,
	    storage.scratch, sizeof(storage.scratch));
	lck_mtx_unlock(&storage_lock);
	return error;
}

static int partition_flush(void *context)
{
    (void)context;
    return storage.source.flush ? storage.source.flush(storage.source.context):LK_BLOCK_READ_ONLY;
}
static lk_u64 platform_map(lk_u64 address,lk_u64 size)
{ return ml_io_map(address,size); }
static void report_ufs_link(const struct lk_dma_io *io,const struct lk_ufs_link_state *link,int error)
{
    struct lk_ufs_snapshot h;lk_ufs_snapshot(io,&h);
    printf("YukinoXNU: UFS link status=%d stage=%u reset=%d IP=0x%x probe=0x%x/0x%x\n",
        error,link->stage,link->restarted,link->ip_version,link->probe_before,link->probe_after);
    printf("YukinoXNU: UFS refclk=0x%x/0x%x gates=0x%x/0x%x firmware=0x%x result=0x%llx\n",
        link->refclk_before,link->refclk_after,link->clock_ao,link->clock_pdn,
        link->firmware_command,link->firmware_result);
    for(unsigned i=0;i<link->startup_count;++i)
        printf("YukinoXNU: UFS startup%u result=0x%x HCS=0x%x probe=0x%x\n",
            i+1,link->startup_result[i],link->startup_status[i],link->startup_probe[i]);
    if(!error)return;
    printf("YukinoXNU: UFS UIC cmd=0x%x arg=0x%x result=0x%x IS=0x%x HCS=0x%x DBR=0x%x\n",
        link->uic.command,link->uic.argument,link->uic.result,h.interrupts,h.status,h.doorbell);
    printf("YukinoXNU: UFS UIC PA=0x%x DL=0x%x NL=0x%x TL=0x%x DME=0x%x\n",
        link->uic.errors[0] ? link->uic.errors[0]:h.uic[0],
        link->uic.errors[1] ? link->uic.errors[1]:h.uic[1],
        link->uic.errors[2] ? link->uic.errors[2]:h.uic[2],
        link->uic.errors[3] ? link->uic.errors[3]:h.uic[3],
        link->uic.errors[4] ? link->uic.errors[4]:h.uic[4]);
}
static void report_gpt(const char *copy,const struct lk_gpt_check *c)
{
    if(!c->stage)return;
    printf("YukinoXNU: GPT %s status=%d stage=%s header=%llu signature=0x%llx\n",
        copy,c->error,c->stage,c->header,c->signature);
    printf("YukinoXNU: GPT revision=0x%x bytes=%u reserved=0x%x current=%llu alternate=%llu usable=%llu..%llu\n",
        c->revision,c->header_size,c->reserved,c->current,c->alternate,c->first,c->last);
    printf("YukinoXNU: GPT table=%llu entries=%u x %u CRC=0x%x/0x%x entry=%u range=%llu..%llu\n",
        c->table,c->entries,c->entry_size,c->crc_expected,c->crc_actual,
        c->entry_index,c->entry_first,c->entry_last);
}
static void report_ufs_features(void)
{
    const struct lk_ufs_device_info *i=&storage.ufs_info;
    printf("YukinoXNU: UFS features ufs=0x%x ext=0x%x HPB=%u WB=%u qdepth=%u "
           "hpb_ver=0x%x hpb_ctrl=0x%x wb_type=%u wb_preserve=%u wb_shared=%u "
           "psa_max=0x%x psa_timeout=%u\n",
        i->ufs_features,i->ext_features,!!(i->ext_features&(1U<<7)),
        !!(i->ext_features&(1U<<8)),i->queue_depth,i->hpb_version,
        i->hpb_control,i->wb_type,i->wb_preserve,i->wb_shared_alloc_units,
        i->psa_max_data,i->psa_timeout);
}

static void ufs_selftest(void)
{
    uint32_t mode=0;
    if(!PE_parse_boot_argn("yukino-ufs-selftest",&mode,sizeof(mode)) || !mode)return;
    if(!storage.disk.read || !storage.disk.count)return;
    unsigned char *original=storage.scratch;
    unsigned char *pattern=storage.scratch+4096;
    lk_u64 last=storage.disk.count-1;
    int e0=storage.disk.read(NULL,0,1,original);
    int el=storage.disk.read(NULL,last,1,pattern);
    printf("YukinoXNU: UFS selftest read-only lba0=%d last_lba=%llu last_status=%d %s\n",
        e0,(unsigned long long)last,el,(e0||el)?"FAIL":"PASS");
    if(mode<2)return;
    uint64_t lba=0;
    if(!PE_parse_boot_argn("yukino-ufs-selftest-lba",&lba,sizeof(lba)) ||
       lba>=storage.disk.count || !storage.disk.write) {
        printf("YukinoXNU: UFS selftest write skipped: need yukino-ufs-selftest-lba and rw root\n");
        return;
    }
    int e=storage.disk.read(NULL,lba,1,original);
    if(e){printf("YukinoXNU: UFS selftest write FAIL: backup read=%d\n",e);return;}
    for(unsigned i=0;i<4096;i++)pattern[i]=(unsigned char)(i*37U+0xa5U);
    e=storage.disk.write(NULL,lba,1,pattern);
    if(!e && storage.disk.flush)e=storage.disk.flush(NULL);
    unsigned char check[4096];
    if(!e)e=storage.disk.read(NULL,lba,1,check);
    int same=!e && !memcmp(check,pattern,4096);
    int restore=storage.disk.write(NULL,lba,1,original);
    if(!restore && storage.disk.flush)restore=storage.disk.flush(NULL);
    printf("YukinoXNU: UFS selftest write lba=%llu data=%s restore=%s %s\n",
        (unsigned long long)lba,same?"PASS":"FAIL",restore?"FAIL":"PASS",
        (!e&&same&&!restore)?"PASS":"FAIL");
}

static int scan_ufs(const struct lk_dma_io *io,unsigned *available)
{
    char wanted[64]={0};
    PE_parse_boot_argn("yukino-root-partition",wanted,sizeof(wanted));
    int error;unsigned matches=0;*available=0;
    for (unsigned lun=0;lun<8;++lun) {
        if(!(storage.ufs_info.enabled_luns&(1U<<lun)))continue;
        struct lk_block disk;
        error=lk_ufs_device_open(&storage.ufs,lun,&storage.units[lun],&disk);
        if (error) {
            printf("YukinoXNU: UFS LUN%u status=%d OCS=%u SCSI=%u sense=%u/%u/%u\n",lun,error,
                storage.ufs.ocs,storage.ufs.scsi_status,storage.ufs.sense_key,storage.ufs.asc,storage.ufs.ascq);
            printf("YukinoXNU: UFS CDB=0x%x response=0x%x header1=0x%x header2=0x%x retries=%u sense_format=0x%x valid=%u bytes=%u source=%s\n",
                storage.ufs.opcode,storage.ufs.response_code,storage.ufs.response_word1,
                storage.ufs.response_word2,storage.ufs.retries,storage.ufs.sense_format,
                storage.ufs.sense_valid,storage.ufs.sense_length,
                storage.ufs.sense_from_request ? "request-sense":"response");
            if(storage.ufs.sense_length){
                printf("YukinoXNU: UFS sense raw:");
                for(unsigned i=0;i<storage.ufs.sense_length;++i)printf(" %02x",storage.ufs.sense[i]);
                printf("\n");
            }
            if (!storage.ufs.ready) {
                struct lk_ufs_snapshot failed;
                lk_ufs_snapshot(io,&failed);
                printf("YukinoXNU: UFS failed stage=%u DMA=0x%llx list=0x%llx RUN=0x%x\n",
                    storage.ufs.stage,io->physical,(uint64_t)failed.list_high<<32|failed.list_low,failed.running);
                printf("YukinoXNU: UFS HCS=0x%x IS=0x%x DBR=0x%x AHIT=0x%x response=0x%x\n",
                    failed.status,failed.interrupts,failed.doorbell,failed.ahit,storage.ufs.response);
                printf("YukinoXNU: UFS UIC PA=0x%x DL=0x%x NL=0x%x TL=0x%x DME=0x%x\n",
                    failed.uic[0],failed.uic[1],failed.uic[2],failed.uic[3],failed.uic[4]);
                return error;
            }
            continue;
        }
        ++*available;
        printf("YukinoXNU: UFS LUN%u blocks=%llu block_size=%u MiB=%llu read-only\n",lun,
            disk.count,disk.size,disk.count*disk.size>>20);
        if (!wanted[0]) continue;
        struct lk_gpt_partition partition;
        struct lk_gpt_report report;
        error=lk_gpt_find_report(&disk,wanted,storage.scratch,sizeof(storage.scratch),&partition,&report);
        if (error==LK_BLOCK_NOT_FOUND) {
            if(report.primary.table_valid || report.backup.table_valid)
                printf("YukinoXNU: UFS LUN%u valid GPT has no partition=%s\n",lun,wanted);
            continue;
        }
        if (error) {
            printf("YukinoXNU: UFS LUN%u GPT partition=%s status=%d\n",lun,wanted,error);
            report_gpt("primary",&report.primary);report_gpt("backup",&report.backup);
            if(error==LK_BLOCK_IO || error==LK_BLOCK_TIMEOUT)
                printf("YukinoXNU: GPT read CDB=0x%x OCS=%u SCSI=%u sense=%u/%u/%u\n",
                    storage.ufs.opcode,storage.ufs.ocs,storage.ufs.scsi_status,
                    storage.ufs.sense_key,storage.ufs.asc,storage.ufs.ascq);
            return error;
        }
        if (matches++) return LK_BLOCK_INVALID;
        printf("YukinoXNU: UFS LUN%u partition=%s first=%llu blocks=%llu GPT=%s\n",lun,wanted,
            partition.first,partition.count,report.used_backup ? "backup":"primary");
        storage.source=disk; storage.partition_first=partition.first;
        storage.disk=(struct lk_block){NULL,partition.count,disk.size,partition_read,NULL,NULL};
        struct lk_gpt_partition data_partition;
        struct lk_gpt_report data_report;
        if (!lk_gpt_find_report(&storage.source,"iosdata",storage.scratch,sizeof(storage.scratch),
            &data_partition,&data_report) && data_partition.count) {
            storage.data_first=data_partition.first;
            storage.data_disk=(struct lk_block){NULL,data_partition.count,storage.source.size,
                data_partition_read,data_partition_write,NULL};
            printf("YukinoXNU: UFS LUN%u partition=iosdata first=%llu blocks=%llu GPT=%s\n",lun,
                data_partition.first,data_partition.count,
                data_report.used_backup ? "backup":"primary");
        } else {
            /* Split iosroot: [0 .. vhfs MiB) = RO APFS root (/dev/yukino0),
             * [vhfs MiB .. vhfs + size MiB) = RW HFSX /private/var (/dev/yukino1). */
            uint32_t vhfs_mib = 0, vhfs_sz_mib = 0;
            PE_parse_boot_argn("vhfs", &vhfs_mib, sizeof(vhfs_mib));
            PE_parse_boot_argn("vhfs_sz", &vhfs_sz_mib, sizeof(vhfs_sz_mib));
            if (vhfs_mib > 0 && storage.source.size) {
                if (!vhfs_sz_mib) vhfs_sz_mib = 16384;
                lk_u64 off_blk = ((lk_u64)vhfs_mib << 20) / storage.source.size;
                lk_u64 cnt_blk = ((lk_u64)vhfs_sz_mib << 20) / storage.source.size;
                if (off_blk < partition.count && cnt_blk > 0 && cnt_blk <= partition.count - off_blk) {
                    storage.disk.count = off_blk;
                    storage.data_first = partition.first + off_blk;
                    storage.data_disk = (struct lk_block){NULL, cnt_blk, storage.source.size,
                        data_partition_read, NULL, NULL};
                    printf("YukinoXNU: UFS split iosroot root=%u MiB data=%u MiB first=%llu blocks=%llu\n",
                        vhfs_mib, vhfs_sz_mib, storage.data_first, cnt_blk);
                }
            }
        }
    }
    if (!wanted[0]) printf("YukinoXNU: UFS probe complete; no root partition selected\n");
    if(matches!=1)return LK_BLOCK_NOT_FOUND;
    if(storage.data_disk.count && storage.data_disk.read){
        lk_u32 signature=0;
        unsigned char header[512];
        int read_error=lk_block_read_bytes(&storage.data_disk,1024,sizeof(header),header,
            storage.scratch,sizeof(storage.scratch));
        if(!read_error){
            signature=((lk_u32)header[0]<<8)|header[1];
            printf("YukinoXNU: UFS data HFS signature=%04x block-size=%u blocks=%u\n",signature,
                ((lk_u32)header[40]<<24)|((lk_u32)header[41]<<16)|((lk_u32)header[42]<<8)|header[43],
                ((lk_u32)header[44]<<24)|((lk_u32)header[45]<<16)|((lk_u32)header[46]<<8)|header[47]);
        } else {
            printf("YukinoXNU: UFS data HFS header read error=%d\n",read_error);
        }
    }
    if(storage.root_rw){
        if (storage.data_disk.count && storage.data_disk.write == NULL &&
            storage.data_first == storage.partition_first + storage.disk.count) {
            /* Split RO-APFS + RW-HFSX mode: arm writes ONLY on the HFSX data slice. */
            int error=lk_ufs_device_enable_writes(storage.source.context,&storage.source,
                storage.data_first,storage.data_disk.count);
            if(error)return error;
            storage.data_disk.write=data_partition_write;
            storage.data_disk.flush=partition_flush;
            printf("YukinoXNU: UFS write window armed first=%llu blocks=%llu data-only (root RO)\n",
                storage.data_first,storage.data_disk.count);
        } else {
            lk_u64 write_end=storage.partition_first+storage.disk.count;
            if(storage.data_disk.count && storage.data_first+storage.data_disk.count>write_end)
                write_end=storage.data_first+storage.data_disk.count;
            int error=lk_ufs_device_enable_writes(storage.source.context,&storage.source,
                storage.partition_first,write_end-storage.partition_first);
            if(error)return error;
            storage.disk.write=partition_write;storage.disk.flush=partition_flush;
            if(storage.data_disk.count){
                storage.data_disk.write=data_partition_write;storage.data_disk.flush=partition_flush;
            }
            printf("YukinoXNU: UFS write window armed first=%llu blocks=%llu root+data\n",
                storage.partition_first,write_end-storage.partition_first);
        }
    }
    return 0;
}
static int initialize_ufs(DTEntry node,const char *compatible,const uint64_t reg[2],struct lk_dma_io *io)
{
    uint32_t mode=0,read_only=0;
    const void *value; unsigned size;
    /* Writes require both a compiled device partition identity and an explicit
     * root-rw boot profile; only the verified GPT interval can be armed. */
    if (SecureDTGetProperty(node,"read-only",&value,&size)!=kSuccess || size!=4) return EINVAL;
    memcpy(&read_only,value,4);if(read_only>1)return EINVAL;
    int writable=0;char wanted[64]={0};
    PE_parse_boot_argn("yukino-root-rw",&writable,sizeof(writable));
    /* APFS System remains read-only; this arms its bounded archive store. */
    if(!writable)PE_parse_boot_argn("yukino-store-rw",&writable,sizeof(writable));
    if(writable==1){
        PE_parse_boot_argn("yukino-root-partition",wanted,sizeof(wanted));
        if(read_only || !wanted[0] || SecureDTGetProperty(node,"root-partition",&value,&size)!=kSuccess ||
           size!=strlen(wanted)+1 || memcmp(value,wanted,size))return EROFS;
        storage.root_rw=1;
    }
    int error=lk_xnu_platform_ufs(compatible,reg[0],reg[1],io,&mode);
    struct lk_ufs_snapshot status;
    lk_ufs_snapshot(io,&status);
    printf("YukinoXNU: UFS ver=0x%x cap=0x%x HCE=0x%x HCS=0x%x DBR=0x%x TMR=0x%x MCQ=0x%x\n",
        status.version,status.cap,status.enable,status.status,status.doorbell,status.task_doorbell,mode);
    if (error) {
        printf("YukinoXNU: UFS inherited queue mode refused status=%d (no takeover)\n",error);
        return native_error(error);
    }
    io->sync=ufs_sync;
    struct lk_ufs_link_state link={0};
    /* Normal source-defined cold probe, then at most one recovery.
     * Recovery may abort only the slot whose DMA/list we own. */
    for(unsigned attempt=0;attempt<2;++attempt){
        error=lk_xnu_platform_ufs_prepare(io,platform_map,&link,attempt ? LK_UFS_RECOVER:LK_UFS_COLD);
        report_ufs_link(io,&link,error);
        if(!error)error=lk_ufs_open_inherited(&storage.ufs,io);
        if(!error)error=lk_ufs_nop(&storage.ufs);
        if(!error && link.restarted)error=lk_ufs_device_init(&storage.ufs);
        if(!error)error=lk_ufs_read_device_info(&storage.ufs,&storage.ufs_info);
        int gear=5; /* Negotiated minimum of host, peer and this ceiling. */
        PE_parse_boot_argn("yukino-ufs-gear",&gear,sizeof(gear));
        if(gear<0 || gear>5)return EINVAL;
        if(!error && !attempt && gear){
            struct lk_ufs_power_state power;
            error=lk_xnu_platform_ufs_power(io,&power,(unsigned)gear);
            printf("YukinoXNU: UFS power status=%d stage=%u mode=0x%x->0x%x RX=G%ux%u TX=G%ux%u HS-series=%u\n",
                error,power.stage,power.before,power.mode,power.rx_gear,power.rx_lanes,
                power.tx_gear,power.tx_lanes,power.hs_series);
            if(error==LK_BLOCK_UNSUPPORTED && !power.changed)error=0;
        }
        if(!error){
            printf("YukinoXNU: UFS device spec=0x%x manufacturer=0x%x LUs=%u enabled=0x%x\n",
                storage.ufs_info.spec_version,storage.ufs_info.manufacturer,
                storage.ufs_info.lun_count,storage.ufs_info.enabled_luns);
            unsigned available;
            error=scan_ufs(io,&available);
            if(!error){
                report_ufs_features();
                ufs_selftest();
            }
            if(!error || storage.ufs.ready)
                return native_error(error);
        }
        printf("YukinoXNU: UFS handshake status=%d host_stage=%u OCS=%u response=0x%x\n",
            error,storage.ufs.stage,storage.ufs.ocs,storage.ufs.response);
        report_ufs_link(io,&link,error);
        if(error==LK_BLOCK_BUSY || error==LK_BLOCK_INVALID || attempt)return native_error(error);
        printf("YukinoXNU: UFS restarting controller and link once\n");
    }
    return native_error(error);
}

static int open_disk(__unused dev_t dev, int flags, __unused int kind, __unused struct proc *p)
{ return !storage.initialized || storage.error ? ENXIO : (flags&FWRITE) && !storage.disk.write ? EROFS:0; }
static int close_disk(__unused dev_t dev, __unused int flags, __unused int kind, __unused struct proc *p)
{ return 0; }
static void strategy(buf_t bp)
{
    uint32_t count=buf_count(bp);
    uint64_t total=storage.disk.count*storage.disk.size;
    uint64_t block=(uint64_t)buf_blkno(bp), offset;
    caddr_t pointer=NULL;
    int error=0;
    buf_setresid(bp,count);
    if (buf_blkno(bp)<0 || block>UINT64_MAX/storage.sector) { error=EINVAL; goto done; }
    offset=block*storage.sector;
    if (offset>total || count>total-offset) { error=EINVAL; goto done; }
    if (!count) goto done;
    if (buf_map(bp,&pointer)) { error=EIO; goto done; }
    uint64_t queued=storage.statistics ? time_us(NULL):0;
    lck_mtx_lock(&storage_lock);
    unsigned direction=(buf_flags(bp)&B_READ) ? 0:1;
    uint64_t started=storage.statistics ? time_us(NULL):0;
    if(storage.statistics)storage.queue_us+=started-queued;
    if (buf_flags(bp)&B_READ) {
        error=lk_block_read_bytes(&storage.disk,offset,count,pointer,storage.scratch,sizeof(storage.scratch));
    } else if (!storage.disk.write) {
        error=LK_BLOCK_READ_ONLY;
    } else {
        error=lk_block_write_bytes(&storage.disk,offset,count,pointer,storage.scratch,sizeof(storage.scratch));
    }
    if(storage.ufs.direct_active)
        panic("YukinoXNU: UFS DMA could not be stopped; refusing to recycle a live BSD buffer");
    uint64_t stats_bytes[2]={0},stats_us[2]={0},stats_errors=0,path[7]={0};int sample=0;
    if(storage.statistics){
        uint64_t elapsed=time_us(NULL)-started;
        ++storage.io_calls[direction];
        storage.io_us[direction]+=elapsed;
        if(!error)storage.io_bytes[direction]+=count;else ++storage.io_errors;
        uint64_t transferred=storage.io_bytes[0]+storage.io_bytes[1];
        if(transferred>=storage.next_sample){
            storage.next_sample=transferred+512ULL*1024*1024;
            memcpy(stats_bytes,storage.io_bytes,sizeof(stats_bytes));
            memcpy(stats_us,storage.io_us,sizeof(stats_us));stats_errors=storage.io_errors;sample=1;
            path[0]=storage.io_calls[0];path[1]=storage.io_calls[1];path[2]=storage.queue_us;
            path[3]=storage.ufs.direct_bytes;path[4]=storage.ufs.bounce_bytes;
            path[5]=storage.read_cache.hits;path[6]=storage.read_cache.misses;
        }
    }
    lck_mtx_unlock(&storage_lock);
    if(sample)printf("YukinoXNU: storage sample read=%llu KiB/%llu us (%llu KiB/s) write=%llu KiB/%llu us (%llu KiB/s) errors=%llu [service time, not benchmark]\n",
        stats_bytes[0]/1024,stats_us[0],stats_us[0] ? (stats_bytes[0]/1024)*1000000/stats_us[0]:0,
        stats_bytes[1]/1024,stats_us[1],stats_us[1] ? (stats_bytes[1]/1024)*1000000/stats_us[1]:0,stats_errors);
    if(sample)printf("YukinoXNU: storage requests R/W=%llu/%llu queue_wait_us=%llu DMA direct/bounce MiB=%llu/%llu cache hit/miss=%llu/%llu\n",
        path[0],path[1],path[2],path[3]>>20,path[4]>>20,path[5],path[6]);
    buf_unmap(bp);
    error=native_error(error);
    if (!error) buf_setresid(bp,0);
done:
    if (error) buf_seterror(bp,error);
    buf_biodone(bp);
}
static int ioctl_disk(__unused dev_t dev, u_long cmd, caddr_t data, __unused int flags,
                      __unused struct proc *p, int character)
{
    uint32_t *small=(void *)data;
    uint64_t *large=(void *)data;
    switch (cmd) {
    case DKIOCGETBLOCKSIZE: *small=storage.sector; return 0;
    case DKIOCSETBLOCKSIZE:
        if (character || *small<512 || *small>4096 || (*small&(*small-1))) return EINVAL;
        storage.sector=*small; return 0;
    case DKIOCGETPHYSICALBLOCKSIZE: *small=storage.disk.size; return 0;
    case DKIOCGETBLOCKCOUNT: *large=storage.disk.count*storage.disk.size/storage.sector; return 0;
    case DKIOCISWRITABLE: *small=storage.disk.write!=NULL; return 0;
    case DKIOCGETMAXBLOCKCOUNTREAD:
    case DKIOCGETMAXBLOCKCOUNTWRITE: *large=0x100000/storage.sector; return 0;
    case DKIOCGETMAXSEGMENTCOUNTREAD:
    case DKIOCGETMAXSEGMENTCOUNTWRITE: *large=1; return 0;
    case DKIOCGETFEATURES: *small=0; return 0; /* full flush; no FUA/UNMAP claim */
    case DKIOCSYNCHRONIZE: {
        const dk_synchronize_t *request=(const void *)data;
        uint64_t capacity=storage.disk.count*storage.disk.size;
        if((request->options & ~DK_SYNCHRONIZE_OPTION_BARRIER) ||
           request->offset>capacity || request->length>capacity-request->offset)return EINVAL;
        /* Full persistence is stronger than a range/barrier-only request. */
        if(!storage.disk.flush)return ENOTSUP;
        lck_mtx_lock(&storage_lock);
        int error=storage.disk.flush(storage.disk.context);
        lck_mtx_unlock(&storage_lock);
        return native_error(error);
    }
    case DKIOCSYNCHRONIZECACHE: {
        if (!storage.disk.flush) return ENOTSUP;
        lck_mtx_lock(&storage_lock);
        int error=storage.disk.flush(storage.disk.context);
        lck_mtx_unlock(&storage_lock);
        return native_error(error);
    }
    default: return ENOTTY;
    }
}
static int bioctl(dev_t d,u_long c,caddr_t a,int f,struct proc *p) { return ioctl_disk(d,c,a,f,p,0); }
static int cioctl(dev_t d,u_long c,caddr_t a,int f,struct proc *p) { return ioctl_disk(d,c,a,f,p,1); }
static int psize(__unused dev_t d)
{ return storage.error ? -1 : (int)MIN(storage.disk.count*storage.disk.size/storage.sector,INT_MAX); }
static int read_disk(dev_t d,struct uio *u,__unused int f)
{ return physio(strategy,NULL,d,B_READ,minphys,u,(int)storage.sector); }
static int write_disk(dev_t d,struct uio *u,__unused int f)
{ return storage.disk.write ? physio(strategy,NULL,d,B_WRITE,minphys,u,(int)storage.sector):EROFS; }
static const struct bdevsw bops={.d_open=open_disk,.d_close=close_disk,.d_strategy=strategy,
    .d_ioctl=bioctl,.d_dump=eno_dump,.d_psize=psize,.d_type=D_DISK};
static const struct cdevsw cops={.d_open=open_disk,.d_close=close_disk,.d_read=read_disk,
    .d_write=write_disk,.d_ioctl=cioctl,.d_stop=eno_stop,.d_reset=eno_reset,.d_select=eno_select,
    .d_mmap=eno_mmap,.d_strategy=eno_strat,.d_reserved_1=eno_getc,.d_reserved_2=eno_putc,.d_type=D_DISK};

/* The second block device is the writable HFS data partition. It shares the
 * UFS controller, DMA scratch and lock with the root device; only the GPT
 * window and bdev sector size differ. */
static void data_strategy(buf_t bp)
{
    uint32_t count=buf_count(bp);
    uint64_t total=storage.data_disk.count*storage.data_disk.size;
    uint64_t block=(uint64_t)buf_blkno(bp), offset;
    caddr_t pointer=NULL;
    int error=0;
    buf_setresid(bp,count);
    if (buf_blkno(bp)<0 || block>UINT64_MAX/storage.data_sector) { error=EINVAL; goto done; }
    offset=block*storage.data_sector;
    if (offset>total || count>total-offset) { error=EINVAL; goto done; }
    if (!count) goto done;
    if (buf_map(bp,&pointer)) { error=EIO; goto done; }
    lck_mtx_lock(&storage_lock);
    if (buf_flags(bp)&B_READ)
        error=lk_block_read_bytes(&storage.data_disk,offset,count,pointer,storage.scratch,sizeof(storage.scratch));
    else if (!storage.data_disk.write)
        error=LK_BLOCK_READ_ONLY;
    else
        error=lk_block_write_bytes(&storage.data_disk,offset,count,pointer,storage.scratch,sizeof(storage.scratch));
    if(storage.ufs.direct_active)
        panic("YukinoXNU: UFS DMA could not be stopped; refusing to recycle a live BSD buffer");
    lck_mtx_unlock(&storage_lock);
    buf_unmap(bp);
    error=native_error(error);
    if (!error) buf_setresid(bp,0);
done:
    if (error) buf_seterror(bp,error);
    buf_biodone(bp);
}
static int data_ioctl(dev_t d,u_long cmd,caddr_t data,int flags,struct proc *p,int character)
{
    uint32_t *small=(void *)data;
    uint64_t *large=(void *)data;
    (void)d;(void)flags;(void)p;
    switch (cmd) {
    case DKIOCGETBLOCKSIZE: *small=storage.data_sector; return 0;
    case DKIOCSETBLOCKSIZE:
        if (character || *small<512 || *small>4096 || (*small&(*small-1))) return EINVAL;
        storage.data_sector=*small; return 0;
    case DKIOCGETPHYSICALBLOCKSIZE: *small=storage.data_disk.size; return 0;
    case DKIOCGETBLOCKCOUNT: *large=storage.data_disk.count*storage.data_disk.size/storage.data_sector; return 0;
    case DKIOCISWRITABLE: *small=storage.data_disk.write!=NULL; return 0;
    case DKIOCGETMAXBLOCKCOUNTREAD:
    case DKIOCGETMAXBLOCKCOUNTWRITE: *large=0x100000/storage.data_sector; return 0;
    case DKIOCGETMAXSEGMENTCOUNTREAD:
    case DKIOCGETMAXSEGMENTCOUNTWRITE: *large=1; return 0;
    case DKIOCGETFEATURES: *small=0; return 0;
    case DKIOCSYNCHRONIZE: {
        const dk_synchronize_t *request=(const void *)data;
        uint64_t capacity=storage.data_disk.count*storage.data_disk.size;
        if((request->options & ~DK_SYNCHRONIZE_OPTION_BARRIER) ||
           request->offset>capacity || request->length>capacity-request->offset)return EINVAL;
        if(!storage.data_disk.flush)return ENOTSUP;
        lck_mtx_lock(&storage_lock);
        int error=storage.data_disk.flush(storage.data_disk.context);
        lck_mtx_unlock(&storage_lock);
        return native_error(error);
    }
    case DKIOCSYNCHRONIZECACHE:
        if (!storage.data_disk.flush) return ENOTSUP;
        lck_mtx_lock(&storage_lock);
        int error=storage.data_disk.flush(storage.data_disk.context);
        lck_mtx_unlock(&storage_lock);
        return native_error(error);
    default: return ENOTTY;
    }
}
static int data_open(dev_t d,int flags,int kind,struct proc *p)
{ (void)d;(void)kind;(void)p;return !storage.data_disk.count ? ENXIO : (flags&FWRITE)&&!storage.data_disk.write ? EROFS:0; }
static int data_close(dev_t d,int flags,int kind,struct proc *p)
{ (void)d;(void)flags;(void)kind;(void)p;return 0; }
static int data_psize(dev_t d)
{ (void)d;return storage.data_disk.count ? (int)MIN(storage.data_disk.count*storage.data_disk.size/storage.data_sector,INT_MAX) : -1; }
static int data_bioctl(dev_t d,u_long c,caddr_t a,int f,struct proc *p) { return data_ioctl(d,c,a,f,p,0); }
static int data_cioctl(dev_t d,u_long c,caddr_t a,int f,struct proc *p) { return data_ioctl(d,c,a,f,p,1); }
static int data_read_disk(dev_t d,struct uio *u,int f)
{ (void)f;return physio(data_strategy,NULL,d,B_READ,minphys,u,(int)storage.data_sector); }
static int data_write_disk(dev_t d,struct uio *u,int f)
{ (void)f;return storage.data_disk.write ? physio(data_strategy,NULL,d,B_WRITE,minphys,u,(int)storage.data_sector):EROFS; }
static const struct bdevsw data_bops={.d_open=data_open,.d_close=data_close,.d_strategy=data_strategy,
    .d_ioctl=data_bioctl,.d_dump=eno_dump,.d_psize=data_psize,.d_type=D_DISK};
static const struct cdevsw data_cops={.d_open=data_open,.d_close=data_close,.d_read=data_read_disk,
    .d_write=data_write_disk,.d_ioctl=data_cioctl,.d_stop=eno_stop,.d_reset=eno_reset,.d_select=eno_select,
    .d_mmap=eno_mmap,.d_strategy=eno_strat,.d_reserved_1=eno_getc,.d_reserved_2=eno_putc,.d_type=D_DISK};

static int initialize(void)
{
    if(!storage.initialized){
        int stats=0;
        storage.statistics=PE_parse_boot_argn("yukino-storage-stats",&stats,sizeof(stats)) && stats==1;
        storage.next_sample=64ULL*1024*1024;
    }
    if (storage.initialized) return storage.error;
    storage.initialized=1; storage.error=ENXIO; storage.sector=512; storage.data_sector=512;
    DTEntry node;
    const void *value;
    unsigned size;
    uint64_t reg[2];
    if (SecureDTLookupEntry(NULL,"/yukino-storage",&node)!=kSuccess ||
        SecureDTGetProperty(node,"compatible",&value,&size)!=kSuccess || !size || size>64 ||
        ((const char *)value)[size-1]!=0) return ENXIO;
    char compatible[64]; memcpy(compatible,value,size);
    bool virtio=!strcmp(compatible,"qemu,virtio-blk-mmio");
    if (SecureDTGetProperty(node,"reg",&value,&size)!=kSuccess || size!=sizeof(reg)) return ENXIO;
    memcpy(reg,value,sizeof(reg));
    /* This backend is an explicit QEMU model, never an MT6985 address guess. */
    if (virtio && (reg[0]!=0x0a000000 || reg[1]!=0x4000)) return EINVAL;
    if (!virtio) {
        /* Resource admissibility is SoC-owned. No MMIO is accessed here until
         * the platform accepts the exact resource and protocol identity. */
        if (lk_xnu_platform_ufs_resource(compatible,reg[0],reg[1]))
            return ENXIO;
    }
    storage.regs=ml_io_map(reg[0],reg[1]);
    if (!storage.regs) return ENOMEM;
    vm_offset_t base=storage.regs, selected=virtio ? 0:storage.regs;
    for (unsigned i=0;virtio && i<32;++i) {
        storage.regs=base+i*0x200;
        if (mmio_read(NULL,0)==0x74726976 && mmio_read(NULL,8)==2) {
            if (selected) return EINVAL;
            selected=storage.regs;
        }
    }
    if (!selected) return ENXIO;
    storage.regs=selected;
    if (kmem_alloc_contig(kernel_map,&storage.allocation,LK_VIRTIO_DMA_BYTES,PAGE_MASK,0,0,
        KMA_DATA|KMA_ZERO|KMA_PERMANENT,VM_KERN_MEMORY_IOKIT)!=KERN_SUCCESS) return ENOMEM;
    ppnum_t pn=pmap_find_phys(kernel_pmap,storage.allocation);
    if (!pn) return ENOMEM;
    struct lk_dma_io io={NULL,mmio_read,mmio_write,time_us,coherent_sync,
        (void *)storage.allocation,ptoa_64(pn),LK_VIRTIO_DMA_BYTES};
    int error;
    if (virtio) error=native_error(lk_virtio_block_open(&storage.virtio,&io,&storage.disk));
    else error=initialize_ufs(node,compatible,reg,&io);
    if (error) return error;
    int direct=1;PE_parse_boot_argn("yukino-ufs-direct",&direct,sizeof(direct));
    if(!virtio && direct==1){
        storage.ufs.direct.physical=direct_physical;
        storage.ufs.direct.sync=direct_sync;
        storage.ufs.direct.page_size=(lk_u32)page_size;
        storage.ufs.direct.cache_line=4U<<((__builtin_arm_rsr64("CTR_EL0")>>16)&15);
        printf("YukinoXNU: UFS pinned scatter/gather DMA enabled (unaligned requests use bounce)\n");
    }
    int read_cache=1;
    PE_parse_boot_argn("yukino-read-cache",&read_cache,sizeof(read_cache));
    if(!virtio && read_cache && kmem_alloc(kernel_map,&storage.read_cache_memory,LK_BLOCK_CACHE_BYTES,
            KMA_DATA|KMA_PERMANENT,VM_KERN_MEMORY_IOKIT)==KERN_SUCCESS){
        error=lk_block_cache_open(&storage.read_cache,&storage.disk,(void *)storage.read_cache_memory,LK_BLOCK_CACHE_BYTES);
        if(error)return native_error(error);
        printf("YukinoXNU: UFS adaptive read cache 1024 KiB, synchronous writes\n");
    }
    storage.bmajor=bdevsw_add(-1,&bops);
    if (storage.bmajor<0) return ENXIO;
    storage.cmajor=cdevsw_add_with_bdev(-1,&cops,storage.bmajor);
    if (storage.cmajor<0) return ENXIO;
    storage.device=makedev(storage.bmajor,0);
    if (!devfs_make_node(storage.device,DEVFS_BLOCK,UID_ROOT,GID_OPERATOR,0640,"yukino0") ||
        !devfs_make_node(makedev(storage.cmajor,0),DEVFS_CHAR,UID_ROOT,GID_OPERATOR,0640,"ryukino0")) return ENXIO;
    if (storage.data_disk.count) {
        storage.data_bmajor=bdevsw_add(-1,&data_bops);
        if (storage.data_bmajor<0) return ENXIO;
        storage.data_cmajor=cdevsw_add_with_bdev(-1,&data_cops,storage.data_bmajor);
        if (storage.data_cmajor<0) return ENXIO;
        storage.data_device=makedev(storage.data_bmajor,0);
        if (!devfs_make_node(storage.data_device,DEVFS_BLOCK,UID_ROOT,GID_OPERATOR,0640,"yukino1") ||
            !devfs_make_node(makedev(storage.data_cmajor,0),DEVFS_CHAR,UID_ROOT,GID_OPERATOR,0640,"ryukino1"))
            return ENXIO;
    }
    storage.error=0;
    printf("YukinoXNU: block root %s %llu MiB %s\n",virtio ? "virtio":"UFS",storage.disk.count*storage.disk.size>>20,
           storage.disk.write ? "read-write":"read-only");
    if (storage.data_disk.count)
        printf("YukinoXNU: block data UFS %llu MiB %s device=yukino1\n",
            storage.data_disk.count*storage.data_disk.size>>20,
            storage.data_disk.write ? "read-write":"read-only");
    return 0;
}
int yukino_storage_rootdev(dev_t *device)
{
    if (!device) return EINVAL;
    int error=initialize();
    storage.error=error;
    if (!error) {
        /* The bsd_init storage probe is a no-op without the explicit probe
         * boot arg; this is the first point where the GPT and ext4 reader are
         * guaranteed to have a live storage.source. */
        extern int pearl_nv_probe(void);
        pearl_nv_probe();
        *device=storage.device;
    }
    return error;
}
void yukino_storage_probe(void)
{
    int probe=0;
    if (!PE_parse_boot_argn("yukino-storage-probe",&probe,sizeof(probe)) || probe!=1) return;
    int error=initialize(); storage.error=error;
    printf("YukinoXNU: storage probe status=%d\n",error);
}

/* Create a directory below an already mounted root. The data volume is first
 * exposed at /Volumes/Data; /private/var migration is a separate step. */
static int ensure_root_dir(const char *path)
{
    vfs_context_t ctx = vfs_context_current();
    vnode_t vp = NULL;
    if (!vnode_lookup(path, 0, &vp, ctx)) {
        int error = vnode_vtype(vp) == VDIR ? 0 : ENOTDIR;
        vnode_put(vp);
        return error;
    }
    const char *slash = strrchr(path, '/');
    if (!slash || !slash[1]) return EINVAL;
    char parent_path[256];
    size_t length = (size_t)(slash - path);
    if (length == 0) {
        parent_path[0] = '/';
        parent_path[1] = 0;
    } else {
        if (length >= sizeof(parent_path)) return ENAMETOOLONG;
        memcpy(parent_path, path, length);
        parent_path[length] = 0;
    }
    vnode_t parent = NULL;
    int error = vnode_lookup(parent_path, 0, &parent, ctx);
    if (error) return error;
    struct componentname cn;
    memset(&cn, 0, sizeof(cn));
    cn.cn_nameiop = CREATE;
    cn.cn_flags = ISLASTCN;
    cn.cn_nameptr = cn.cn_pnbuf = __DECONST(char *, slash + 1);
    cn.cn_namelen = (int)strlen(slash + 1);
    cn.cn_pnlen = cn.cn_namelen + 1;
    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_SET(&va, va_mode, 0755);
    VATTR_SET(&va, va_uid, 0);
    VATTR_SET(&va, va_gid, 0);
    vnode_t created = NULL;
    error = VNOP_MKDIR(parent, &created, &cn, &va, ctx);
    if (!error) {
        cache_purge_negatives(parent);
        (void)VNOP_FSYNC(parent, MNT_WAIT, ctx);
    }
    if (created) vnode_put(created);
    vnode_put(parent);
    return error;
}

int yukino_data_mount(void)
{
    if (!storage.data_disk.count || !storage.data_device) {
        printf("YukinoXNU: data mount unavailable (no iosdata)\n");
        return ENODEV;
    }
    int error = ensure_root_dir("/Volumes");
    if (!error) error = ensure_root_dir("/Volumes/Data");
    if (error) {
        printf("YukinoXNU: data mountpoint error=%d\n", error);
        return error;
    }
    char *device = "/dev/yukino1";
    error = kernel_mount("hfs", NULLVP, NULLVP, "/Volumes/Data", device, 0, 0,
        KERNEL_MOUNT_NOAUTH | KERNEL_MOUNT_KDEVPATH, vfs_context_kernel());
    printf("YukinoXNU: data mount /Volumes/Data error=%d capacity=%llu MiB\n",
        error, storage.data_disk.count * storage.data_disk.size >> 20);
    return error;
}
