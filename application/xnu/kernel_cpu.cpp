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
extern char const_boot_args[];
extern char bootstrap_pagetables[];
extern char sysreg_restore[];
extern uint64_t cpu_ttep;
extern "C" vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
#include <lk/xnu_irq.h>
void yukino_secondary_entry(void);
void *processor_to_cpu_datap(processor_t);
boolean_t yukino_cpu_signal_ready(unsigned int);
processor_t thread_bind(processor_t);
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
};

OSDefineMetaClassAndStructors(YukinoCPU, IOCPU);
static YukinoCPU *cpus[MAX_CPUS];
static uint32_t registered;
static uint32_t start_all_claimed;
volatile uint32_t yukino_secondary_stage;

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
    uint64_t deadline;nanoseconds_to_deadline(10*NSEC_PER_SEC,&deadline);
    while(__atomic_load_n(&registered,__ATOMIC_ACQUIRE)!=topology->num_cpus){
        if(mach_absolute_time()>deadline)panic("YukinoXNU: CPU nub registration timeout");
        IOSleep(1);
    }
    /* Initialize the actual boot CPU first; it need not have logical ID zero.
     * The boot CPU is already executing this thread, so processor_start()
     * only runs its machine init. It does not need a startup SGI; waiting for
     * one leaves initialized set but yukino_cpu_signal_ready false and turns
     * every boot into a cpu%u startup/SGI timeout. */
    /* Keep the startup thread on the ADT boot CPU. The thread can otherwise
     * migrate onto a secondary and then wait for its own startup SGI. */
    unsigned boot=topology->boot_cpu->cpu_id;
    IOLog("YukinoXNU: XNU startAll current=%d adt_boot=%u\n",cpu_number(),boot);
    thread_bind(__atomic_load_n(&cpus[boot],__ATOMIC_ACQUIRE)->machProcessor);
    /* Bring the A78 cluster online before the A55s: the first A55 secondary
     * currently stalls before initCPU, and this ordering makes that cluster
     * specific instead of hiding the A78 result behind the A55 timeout. */
    unsigned order[MAX_CPUS], order_count=0;
    order[order_count++]=boot;
    for(unsigned i=0;i<topology->num_cpus;++i)
        if(i!=boot && i>=4) order[order_count++]=i;
    for(unsigned i=0;i<topology->num_cpus;++i)
        if(i!=boot && i<4) order[order_count++]=i;
    for(unsigned pass=0;pass<order_count;++pass){
        unsigned i=order[pass];
        YukinoCPU *cpu=__atomic_load_n(&cpus[i],__ATOMIC_ACQUIRE);
        kern_return_t status=processor_start(cpu->machProcessor);
        if(status!=KERN_SUCCESS)panic("YukinoXNU: cpu%u processor_start failed: %d",i,status);
        if(i==boot || i==(unsigned)cpu_number()){
            IOLog("YukinoXNU: XNU cpu%u affinity=0x%x online (current/boot)\n",i,topology->cpus[i].phys_id);
            continue;
        }
        nanoseconds_to_deadline(5*NSEC_PER_SEC,&deadline);
        while(!__atomic_load_n(&cpu->initialized,__ATOMIC_ACQUIRE) || !yukino_cpu_signal_ready(i)){
            if(mach_absolute_time()>deadline){
                volatile unsigned *sp=(volatile unsigned *)ml_io_map(0x48091000,0x1000);
                panic("YukinoXNU: cpu%u startup/SGI timeout pass=%u i=%u boot=%u current=%d num=%u init=%u sig=%u pstage=%u cstage=%u",
                    i,pass,i,boot,cpu_number(),topology->num_cpus,
                    (unsigned)__atomic_load_n(&cpu->initialized,__ATOMIC_ACQUIRE),
                    (unsigned)yukino_cpu_signal_ready(i),
                    sp ? *sp : 0, yukino_secondary_stage);
            }
            IOSleep(1);
        }
        IOLog("YukinoXNU: XNU cpu%u affinity=0x%x online, SGI delivered\n",i,topology->cpus[i].phys_id);
    }
    int verify=0;
    if(PE_parse_boot_argn("yukino-irq-test",&verify,sizeof(verify)) && verify){
        for(unsigned i=0;i<topology->num_cpus;++i){
            thread_bind(__atomic_load_n(&cpus[i],__ATOMIC_ACQUIRE)->machProcessor);
            thread_block(THREAD_CONTINUE_NULL);
            if(cpu_number()!=(int)i)panic("YukinoXNU: scheduler migration to cpu%u failed",i);
        }
        thread_bind(PROCESSOR_NULL);
        IOLog("YukinoXNU: XNU scheduler visited=%u/%u\n",topology->num_cpus,topology->num_cpus);
    }
    ml_cpu_init_completed();
    __atomic_load_n(&cpus[boot],__ATOMIC_ACQUIRE)->cpusRunning();
    IOService::publishResource(gIOAllCPUInitializedKey,kOSBooleanTrue);
    ml_set_max_cpus(topology->max_cpu_id+1);
    IOLog("YukinoXNU: XNU SMP online=%u/%u\n",topology->num_cpus,topology->num_cpus);
    thread_terminate(current_thread());
}

void YukinoCPU::free(void) { OSSafeReleaseNULL(cpuName); IOCPU::free(); }
void YukinoCPU::initCPU(bool boot)
{
    yukino_secondary_stage = 11;
    if (!boot) panic("YukinoXNU: CPU resume unavailable");
    assert(cpu_number() == (int)getCPUNumber());
    ml_broadcast_cpu_event(CPU_BOOTED,getCPUNumber());
    /* Secondary initCPU runs with IRQs masked; wait for its SGI in startAll. */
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
kern_return_t YukinoCPU::startCPU(vm_offset_t entry,vm_offset_t context)
{
    const ml_topology_info_t *topology=ml_get_topology_info();
    const ml_topology_cpu_t *cpu=&topology->cpus[getCPUNumber()];
    if(entry || context || cpu==topology->boot_cpu || __atomic_load_n(&initialized,__ATOMIC_ACQUIRE))
        panic("YukinoXNU: unsupported CPU restart");
    __asm__ volatile("dsb sy" ::: "memory");
    /* Hand the secondary its own cpu_data physical address. The reset-vector
     * MPIDR lookup is not reliable on this port and can select BootCpuData,
     * which makes the "secondary" re-run the boot-only init path. */
    void *cdp=processor_to_cpu_datap(getMachProcessor());
    /* The secondary enters start_cpu with the MMU off. x20 must be the
     * physical BootArgs copy, not its kernel virtual address. cpu_reset_assist
     * follows cpu_reset_handler in cpu_data (offset 184 on arm64). */
    /* cpu_reset_handler=176, cpu_reset_assist=184 on arm64. The secondary
     * start_cpu builds boot page tables before the MMU, so both the BootArgs
     * and bootstrap_pagetables addresses must be physical. */
    ((uintptr_t *)cdp)[22]=(uintptr_t)ml_static_vtop((vm_offset_t)bootstrap_pagetables);
    /* cpu_tbd_hardware_addr (offset 144 = CPU_RESET_HANDLER-32) carries the
     * physical BootArgs; cpu_reset_assist carries the physical address of the
     * cpu_ttep variable, whose value is the TTBR1 page table. */
    ((uintptr_t *)cdp)[18]=(uintptr_t)ml_static_vtop((vm_offset_t)const_boot_args);
    ((uintptr_t *)cdp)[23]=(uintptr_t)ml_static_vtop((vm_offset_t)&cpu_ttep);
    /* cpu_reset_type is a 32-bit slot at offset 192; common_start uses it
     * before the MMU, so it must hold the physical sysreg_restore address. */
    ((uint32_t *)cdp)[48]=(uint32_t)ml_static_vtop((vm_offset_t)sysreg_restore);
    int32_t status=cpu_on(cpu->phys_id,ml_static_vtop((vm_offset_t)&yukino_secondary_entry),
                          ml_static_vtop((vm_offset_t)cdp));
    if(status)panic("YukinoXNU: cpu%u PSCI CPU_ON failed: %d",getCPUNumber(),status);
    return KERN_SUCCESS;
}

void YukinoCPU::quiesceCPU(void) { panic("YukinoXNU: CPU quiesce unavailable"); }
void YukinoCPU::haltCPU(void) { panic("YukinoXNU: CPU halt unavailable"); }
const OSSymbol *YukinoCPU::getCPUName(void) { return cpuName; }
