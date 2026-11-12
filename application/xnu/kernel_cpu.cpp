/* Native PSCI SMP through IOCPU; all cores use the architected timer/GIC. */
#include <IOKit/IOCPU.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <kern/clock.h>
#include <kern/processor.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <mach/mach_time.h>
extern "C" {
#include <lk/xnu_irq.h>
void yukino_secondary_entry(void);
boolean_t yukino_cpu_signal_ready(unsigned int);
void yukino_smp_validate(const ml_topology_info_t *, processor_t *);
void *processor_to_cpu_datap(processor_t);
void CleanPoC_DcacheRegion_Force(vm_offset_t, size_t);
void yukino_pstore_append(const char *, unsigned);
}

/* Best-effort SMP evidence shares the trace sink's kernel VA and bounded
 * append serialization. The recovery/LK readback does not need a console. */
static void smp_pstore_line(const char *format, ...) __attribute__((format(printf, 1, 2)));
static void smp_pstore_line(const char *format, ...)
{
    char text[160];
    va_list args;
    va_start(args, format);
    int n = vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    if (n > 0) yukino_pstore_append(text, (unsigned)(n < (int)sizeof(text) ? n : (int)sizeof(text) - 1));
}

extern "C" {
struct __attribute__((aligned(64))) YukinoSecondaryFault {
    volatile uint64_t magic;
    volatile uint64_t esr, elr, far, spsr, sp;
    volatile uint64_t x0, x1, x2, x3, x5, x21, x29, x30;
    volatile uint64_t currentel, sctlr, ttbr0, ttbr1, tcr;
};
volatile struct YukinoSecondaryFault yukino_secondary_fault;
volatile uint32_t yukino_cpu_stage[MAX_CPUS];
volatile int yukino_secondary_stage_target;

/* The secondary derives x28's record PA from the published target slot,
 * independently of firmware context_id. Assembly writes offsets 0..120
 * with the MMU off; later stages use the kernel VA instead.
 * Isolate records/cache lines from unrelated mutable kernel data. */
struct __attribute__((aligned(64))) YukinoCpuBootRecord {
    uint64_t stage, mpidr, el, sctlr, tcr, ttbr0, ttbr1, mmfr0, midr, cntfrq;
    uint64_t early_flags, expected_affinity;
    uint64_t entry_context, entry_el, entry_mpidr, entry_sctlr;
    uint64_t release, padding[7]; /* Boot-CPU-owned cache line. */
};
volatile struct YukinoCpuBootRecord yukino_cpu_boot_records[MAX_CPUS];

void yukino_cpu_record_stage(unsigned cpu, unsigned stage)
{
    if (cpu >= MAX_CPUS) return;
    __atomic_store_n(&yukino_cpu_stage[cpu], stage, __ATOMIC_RELEASE);
    __atomic_store_n(&yukino_cpu_boot_records[cpu].stage, (uint64_t)stage, __ATOMIC_RELEASE);
    __asm__ volatile("dc cvac, %0\n\tdsb sy" ::
        "r"((void *)&yukino_cpu_boot_records[cpu]) : "memory");
}
}
static_assert(sizeof(YukinoCpuBootRecord) == 192, "secondary assembly record stride");
static_assert(__builtin_offsetof(YukinoCpuBootRecord, cntfrq) == 72, "secondary assembly fields");
static_assert(__builtin_offsetof(YukinoCpuBootRecord, expected_affinity) == 88, "secondary expected identity");
static_assert(__builtin_offsetof(YukinoCpuBootRecord, entry_context) == 96, "firmware entry state");
static_assert(__builtin_offsetof(YukinoCpuBootRecord, release) == 128, "secondary release cache line");
static_assert(sizeof(YukinoSecondaryFault) == 192, "secondary fault cache lines");

static void boot_record(unsigned cpu, const char *reason)
{
    volatile YukinoCpuBootRecord *r = &yukino_cpu_boot_records[cpu];
    __asm__ volatile("dc ivac, %0\n\tdc ivac, %1\n\tdsb sy" ::
        "r"((void *)r), "r"((void *)((uintptr_t)r + 64)) : "memory");
    IOLog("YukinoXNU: SMP %s cpu=%u stage=%llu cstage=%u mpidr=%llx el=%llu midr=%llx mmfr0=%llx freq=%llu\n",
        reason, cpu, r->stage, yukino_cpu_stage[cpu], r->mpidr, r->el, r->midr, r->mmfr0, r->cntfrq);
    IOLog("YukinoXNU: SMP %s cpu=%u pre-MMU sctlr=%llx tcr=%llx ttbr=%llx/%llx\n",
        reason, cpu, r->sctlr, r->tcr, r->ttbr0, r->ttbr1);
    IOLog("YukinoXNU: SMP %s cpu=%u firmware ctx=%llx el=%llu mpidr=%llx sctlr=%llx\n",
        reason, cpu, r->entry_context, r->entry_el, r->entry_mpidr, r->entry_sctlr);
    smp_pstore_line("SMP %s cpu=%u stage=%llu cstage=%u el=%llu tcr=%llx ttbr=%llx/%llx\n",
        reason, cpu, r->stage, yukino_cpu_stage[cpu], r->el, r->tcr, r->ttbr0, r->ttbr1);
}



class YukinoCPU : public IOCPU {
    OSDeclareDefaultStructors(YukinoCPU);
    const OSSymbol *cpuName = NULL;
    uint32_t initialized = 0;
public:
    static void startAll(void *, wait_result_t);
    bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
    void free(void) APPLE_KEXT_OVERRIDE;
    void initCPU(bool boot) APPLE_KEXT_OVERRIDE;
    void quiesceCPU(void) APPLE_KEXT_OVERRIDE;
    kern_return_t startCPU(vm_offset_t, vm_offset_t) APPLE_KEXT_OVERRIDE;
    void haltCPU(void) APPLE_KEXT_OVERRIDE;
    void signalCPU(IOCPU *target) APPLE_KEXT_OVERRIDE;
    const OSSymbol *getCPUName(void) APPLE_KEXT_OVERRIDE;
    uint32_t is_initialized(void) const {
        return __atomic_load_n(&initialized,__ATOMIC_ACQUIRE);
    }
};

OSDefineMetaClassAndStructors(YukinoCPU, IOCPU);
static YukinoCPU *cpus[MAX_CPUS];
static uint32_t registered;
static uint32_t start_all_claimed;
static int32_t psci(uint32_t function,uint64_t affinity,uint64_t entry,uint64_t context)
{
    DTEntry chosen;const void *value;unsigned size;uint32_t method=0;
    if(SecureDTLookupEntry(NULL,"/chosen",&chosen)!=kSuccess ||
       SecureDTGetProperty(chosen,"psci-method",&value,&size)!=kSuccess || size!=4)
        panic("YukinoXNU: PSCI conduit missing");
    memcpy(&method,value,4);
    register uint64_t x0 __asm__("x0")=function;
    register uint64_t x1 __asm__("x1")=affinity;
    register uint64_t x2 __asm__("x2")=entry;
    register uint64_t x3 __asm__("x3")=context;
#define PSCI_CALL(instruction) __asm__ volatile(instruction : "+r"(x0),"+r"(x1),"+r"(x2),"+r"(x3) : : \
    "x4","x5","x6","x7","x8","x9","x10","x11","x12","x13","x14","x15","x16","x17","cc","memory")
    if(method==1){PSCI_CALL("smc #0");}
    else if(method==2){PSCI_CALL("hvc #0");}
    else panic("YukinoXNU: invalid PSCI conduit");
#undef PSCI_CALL
    return (int32_t)x0;
}
static int32_t cpu_on(uint64_t affinity,uint64_t entry,uint64_t context)
{return psci(0xc4000003,affinity,entry,context);}
extern "C" int yukino_psci_system(int poweroff)
{return psci(poweroff ? 0x84000008:0x84000009,0,0,0);}

static unsigned next_start_cpu(unsigned count, unsigned boot, const bool *started)
{
    if (!count || count > MAX_CPUS || boot >= count) return count;
    if (!started[boot]) return boot;
    /* QQCandy MT6895 starts boot first, then the other CPUs in affinity
     * order. Track actual selections rather than inferring prior passes. */
    for (unsigned n = 0; n < count; ++n)
        if (!started[n]) return n;
    return count;
}

bool YukinoCPU::start(IOService *provider)
{
    const ml_topology_info_t *topology = ml_get_topology_info();

    OSNumber *logical = OSDynamicCast(OSNumber, provider->getProperty("logical-cpu-id"));
    OSData *reg = OSDynamicCast(OSData, provider->getProperty("reg"));
    uint64_t physical = 0;
    if (!logical || !reg || (reg->getLength() != 4 && reg->getLength() != 8)) return false;
    memcpy(&physical, reg->getBytesNoCopy(), reg->getLength());
    if(logical->unsigned32BitValue()>=topology->num_cpus)return false;
    const ml_topology_cpu_t *cpu=&topology->cpus[logical->unsigned32BitValue()];
    if(physical!=cpu->phys_id || topology->num_cpus>MAX_CPUS)return false;
    if (!IOCPU::start(provider)) return false;
    cpuName = OSSymbol::withCStringNoCopy("ARM64 CPU");
    if (!cpuName) return false;
    setCPUNumber(cpu->cpu_id);
    ml_processor_info_t info = {};
    info.cpu_id = reinterpret_cast<cpu_id_t>(this);
    info.phys_id = cpu->phys_id;
    info.log_id = cpu->cpu_id;
    info.cluster_id = cpu->cluster_id;
    info.cluster_type = cpu->cluster_type;
    info.l2_cache_id = cpu->l2_cache_id;
    info.l2_cache_size = cpu->l2_cache_size;
    info.l3_cache_id = cpu->l3_cache_id;
    info.l3_cache_size = cpu->l3_cache_size;
    perfmon_interrupt_handler_func pmi = NULL;
    kern_return_t status = ml_processor_register(&info, &machProcessor, &ipi_handler, &pmi);
    if (status != KERN_SUCCESS || pmi) panic("YukinoXNU: boot CPU registration failed: %d", status);
    registerService();
    __atomic_store_n(&cpus[cpu->cpu_id],this,__ATOMIC_RELEASE);
    __atomic_add_fetch(&registered,1,__ATOMIC_ACQ_REL);
    if(cpu==topology->boot_cpu){
        uint32_t expected=0;
        if (!__atomic_compare_exchange_n(&start_all_claimed,&expected,1,false,
                __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return true;
        thread_t thread;
        status=kernel_thread_start(startAll,NULL,&thread);
        if(status!=KERN_SUCCESS)panic("YukinoXNU: CPU startup thread failed: %d",status);
        thread_deallocate(thread);
    }
    return true;
}

void YukinoCPU::startAll(void *,wait_result_t)
{
    const ml_topology_info_t *topology=ml_get_topology_info();
    uint64_t deadline;
    nanoseconds_to_deadline(10*NSEC_PER_SEC,&deadline);
    while(__atomic_load_n(&registered,__ATOMIC_ACQUIRE)!=topology->num_cpus){
        if(mach_absolute_time()>deadline)panic("YukinoXNU: CPU nub registration timeout");
        IOSleep(1);
    }
    IOLog("YukinoXNU: SMP start boot=%u num=%u\n",
        topology->boot_cpu->cpu_id,topology->num_cpus);
    unsigned boot=topology->boot_cpu->cpu_id;
    bool started[MAX_CPUS] = {};
    for(unsigned pass=0;pass<topology->num_cpus;pass++){
        unsigned i=next_start_cpu(topology->num_cpus,boot,started);
        if(i>=topology->num_cpus)panic("YukinoXNU: no unstarted CPU for pass %u",pass);
        started[i]=true;
        YukinoCPU *cpu=__atomic_load_n(&cpus[i],__ATOMIC_ACQUIRE);
        kern_return_t kr=processor_start(cpu->machProcessor);
        if(kr!=KERN_SUCCESS)panic("YukinoXNU: cpu%u processor_start failed: %d",i,kr);
        IOLog("YukinoXNU: cpu%u processor_start returned, waiting init\n",i);
        uint64_t timer_freq, timer_start, timer_now;
        __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(timer_freq));
        __asm__ volatile("mrs %0, cntpct_el0" : "=r"(timer_start));
        while(!__atomic_load_n(&cpu->initialized,__ATOMIC_ACQUIRE) ||
              !yukino_cpu_signal_ready(i)){
            __asm__ volatile("dc ivac, %0" :: "r"((void *)&yukino_secondary_fault) : "memory");
            __asm__ volatile("dsb sy" ::: "memory");
            if(yukino_secondary_fault.magic==0x5946584e5546414cULL){
                for (unsigned line=64; line<sizeof(yukino_secondary_fault); line+=64)
                    __asm__ volatile("dc ivac, %0" ::
                        "r"((void *)((uintptr_t)&yukino_secondary_fault+line)) : "memory");
                __asm__ volatile("dsb sy" ::: "memory");
                boot_record(i, "fault");
                smp_pstore_line("YukinoXNU: smp fault cpu=%u esr=%llx elr=%llx far=%llx spsr=%llx el=%llx sctlr=%llx ttbr0=%llx stage=%u\n",
                    i,(unsigned long long)yukino_secondary_fault.esr,
                    (unsigned long long)yukino_secondary_fault.elr,
                    (unsigned long long)yukino_secondary_fault.far,
                    (unsigned long long)yukino_secondary_fault.spsr,
                    (unsigned long long)yukino_secondary_fault.currentel,
                    (unsigned long long)yukino_secondary_fault.sctlr,
                    (unsigned long long)yukino_secondary_fault.ttbr0,
                    (unsigned)yukino_cpu_stage[i]);
                panic("YukinoXNU: cpu%u secondary fault esr=%llx elr=%llx far=%llx spsr=%llx sp=%llx x0=%llx x1=%llx x2=%llx x3=%llx x21=%llx el=%llx sctlr=%llx ttbr0=%llx ttbr1=%llx tcr=%llx",
                    i,(unsigned long long)yukino_secondary_fault.esr,
                    (unsigned long long)yukino_secondary_fault.elr,
                    (unsigned long long)yukino_secondary_fault.far,
                    (unsigned long long)yukino_secondary_fault.spsr,
                    (unsigned long long)yukino_secondary_fault.sp,
                    (unsigned long long)yukino_secondary_fault.x0,
                    (unsigned long long)yukino_secondary_fault.x1,
                    (unsigned long long)yukino_secondary_fault.x2,
                    (unsigned long long)yukino_secondary_fault.x3,
                    (unsigned long long)yukino_secondary_fault.x21,
                    (unsigned long long)yukino_secondary_fault.currentel,
                    (unsigned long long)yukino_secondary_fault.sctlr,
                    (unsigned long long)yukino_secondary_fault.ttbr0,
                    (unsigned long long)yukino_secondary_fault.ttbr1,
                    (unsigned long long)yukino_secondary_fault.tcr);
            }
            __asm__ volatile("mrs %0, cntpct_el0" : "=r"(timer_now));
            if(timer_now - timer_start > timer_freq * 5){
                boot_record(i, "timeout");
                smp_pstore_line("YukinoXNU: smp timeout cpu=%u init=%u sig=%u stage=%u fault=%llx\n",
                    i,(unsigned)__atomic_load_n(&cpu->initialized,__ATOMIC_ACQUIRE),
                    (unsigned)yukino_cpu_signal_ready(i),(unsigned)yukino_cpu_stage[i],
                    (unsigned long long)yukino_secondary_fault.magic);
                panic("YukinoXNU: cpu%u startup/SGI timeout init=%u sig=%u stage=%u",
                    i,(unsigned)__atomic_load_n(&cpu->initialized,__ATOMIC_ACQUIRE),
                    (unsigned)yukino_cpu_signal_ready(i),(unsigned)yukino_cpu_stage[i]);
            }
            IOSleep(1);
        }
        IOLog("YukinoXNU: cpu%u affinity=0x%x online\n",i,topology->cpus[i].phys_id);
        boot_record(i, "online");
    }
    ml_cpu_init_completed();
    __atomic_load_n(&cpus[topology->boot_cpu->cpu_id],__ATOMIC_ACQUIRE)->cpusRunning();
    IOService::publishResource(gIOAllCPUInitializedKey,kOSBooleanTrue);
    ml_set_max_cpus(topology->max_cpu_id+1);
    IOLog("YukinoXNU: SMP online=%u/%u\n",topology->num_cpus,topology->num_cpus);
    int test=0;
    if (PE_parse_boot_argn("yukino-smp-test",&test,sizeof(test)) && test==1) {
        processor_t processors[MAX_CPUS];
        for (unsigned i=0;i<topology->num_cpus;++i)
            processors[i]=__atomic_load_n(&cpus[i],__ATOMIC_ACQUIRE)->machProcessor;
        yukino_smp_validate(topology,processors);
    }
    thread_terminate(current_thread());
}

void YukinoCPU::free(void) { OSSafeReleaseNULL(cpuName); IOCPU::free(); }
void YukinoCPU::initCPU(bool boot)
{
    if(!boot)panic("YukinoXNU: CPU resume unavailable");
    assert(cpu_number()==(int)getCPUNumber());
    yukino_cpu_record_stage(getCPUNumber(),15);
    ml_broadcast_cpu_event(CPU_BOOTED,getCPUNumber());
    signalCPU(this);
    setCPUState(kIOCPUStateRunning);
    __atomic_store_n(&initialized,1,__ATOMIC_RELEASE);
}

void YukinoCPU::signalCPU(IOCPU *target)
{
    const ml_topology_info_t *topology=ml_get_topology_info();
    unsigned i=target->getCPUNumber();
    if(i>=topology->num_cpus)panic("YukinoXNU: invalid IPI target");
    yukino_send_ipi(topology->cpus[i].phys_id);
}
kern_return_t YukinoCPU::startCPU(vm_offset_t start_paddr,vm_offset_t arg_paddr)
{
    const ml_topology_info_t *topology=ml_get_topology_info();
    const ml_topology_cpu_t *cpu=&topology->cpus[getCPUNumber()];
    if(start_paddr || arg_paddr || cpu==topology->boot_cpu ||
       __atomic_load_n(&initialized,__ATOMIC_ACQUIRE))
        panic("YukinoXNU: unsupported CPU restart");
    for(size_t i=0;i<sizeof(yukino_secondary_fault)/sizeof(uint64_t);i++)
        ((volatile uint64_t *)&yukino_secondary_fault)[i]=0;
    bzero((void *)&yukino_cpu_boot_records[getCPUNumber()],sizeof(YukinoCpuBootRecord));
    __atomic_store_n(&yukino_cpu_stage[getCPUNumber()],0,__ATOMIC_RELEASE);
    __atomic_store_n(&yukino_secondary_stage_target,getCPUNumber(),__ATOMIC_RELEASE);
    yukino_cpu_boot_records[getCPUNumber()].expected_affinity=cpu->phys_id;
    CleanPoC_DcacheRegion_Force((vm_offset_t)&yukino_secondary_fault,sizeof(yukino_secondary_fault));
    CleanPoC_DcacheRegion_Force((vm_offset_t)&yukino_cpu_boot_records[getCPUNumber()],sizeof(YukinoCpuBootRecord));
    CleanPoC_DcacheRegion_Force((vm_offset_t)&yukino_secondary_stage_target,sizeof(yukino_secondary_stage_target));
    __asm__ volatile("dsb sy" ::: "memory");
    IOLog("YukinoXNU: cpu%u faultrec=0x%llx\n",
        getCPUNumber(),(unsigned long long)ml_static_vtop((vm_offset_t)&yukino_secondary_fault));
    vm_offset_t ep=ml_static_vtop((vm_offset_t)&yukino_secondary_entry);
    vm_offset_t context=ml_static_vtop((vm_offset_t)&yukino_cpu_boot_records[getCPUNumber()]);
    if (!ep || !context || (context & 63))
        panic("YukinoXNU: invalid secondary entry/context mapping");
    smp_pstore_line("YukinoXNU: smp on cpu=%u target=%x entry=%llx ctx=%llx\n",
        getCPUNumber(),cpu->phys_id,(unsigned long long)ep,(unsigned long long)context);
    IOLog("YukinoXNU: cpu%u CPU_ON target=0x%x entry=0x%llx context=0x%llx\n",
        getCPUNumber(),cpu->phys_id,(unsigned long long)ep,(unsigned long long)context);
    __asm__ volatile("dsb sy" ::: "memory");
    int32_t rc=cpu_on(cpu->phys_id,ep,context);
    smp_pstore_line("YukinoXNU: smp on cpu=%u rc=%d\n",getCPUNumber(),rc);
    /* Observe entry before returning through processor_start/console locks.
     * Flags survive later stage changes and distinguish an MPIDR rejection
     * from reaching the MMU-on milestone. No secondary is retried here. */
    if (!rc) {
        volatile YukinoCpuBootRecord *record=&yukino_cpu_boot_records[getCPUNumber()];
        uint64_t begin, now, freq;
        __asm__ volatile("mrs %0, cntpct_el0" : "=r"(begin));
        __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
        for (unsigned polls=0; polls<1000000; ++polls) {
            __asm__ volatile("dc ivac, %0\n\tdc ivac, %1\n\tdsb sy" ::
                "r"((void *)record), "r"((void *)((uintptr_t)record+64)) : "memory");
            if (record->early_flags & 6) break;
            __asm__ volatile("mrs %0, cntpct_el0" : "=r"(now));
            if (!freq || now-begin>freq/5) break;
        }
        boot_record(getCPUNumber(),"early");
        IOLog("YukinoXNU: SMP early cpu=%u flags=%llx expected=%llx observed=%llx\n",
            getCPUNumber(),record->early_flags,record->expected_affinity,record->mpidr);
        if (record->early_flags & 4)
            panic("YukinoXNU: secondary virtual MPIDR mismatch cpu=%u",getCPUNumber());
        __atomic_store_n(&record->release,1ULL,__ATOMIC_RELEASE);
        CleanPoC_DcacheRegion_Force((vm_offset_t)&record->release,64);
        __asm__ volatile("dsb sy\n\tsev" ::: "memory");
    }
    IOLog("YukinoXNU: cpu%u CPU_ON returned %d\n",getCPUNumber(),rc);
    if(rc)panic("YukinoXNU: cpu%u PSCI CPU_ON failed: %d",getCPUNumber(),rc);
    return KERN_SUCCESS;
}

void YukinoCPU::quiesceCPU(void) { panic("YukinoXNU: CPU quiesce unavailable"); }
void YukinoCPU::haltCPU(void) { panic("YukinoXNU: CPU halt unavailable"); }
const OSSymbol *YukinoCPU::getCPUName(void) { return cpuName; }
