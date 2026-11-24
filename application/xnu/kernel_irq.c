#include <lk/gic.h>
#include <lk/xnu_irq.h>
#include <arm/cpu_data.h>
#include <arm/cpu_data_internal.h>
#include <kern/clock.h>
#include <kern/debug.h>
#include <kern/misc_protos.h>
#include <kern/timer_call.h>
#include <kern/processor.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <machine/machine_routines.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <pexpert/arm/protos.h>
#include <pexpert/device_tree.h>

static struct lk_memory_range distributor, redistributors;
static volatile unsigned selftest_callbacks;

int yukino_gic_mask_spi(unsigned irq)
{
    if(!distributor.base || irq<32 || irq>=1020)return -1;
    unsigned bank=(irq/32)*4;uint32_t bit=1U<<(irq%32);
    if(distributor.size<0x184U+bank)return -1;
    volatile uint32_t *d=(volatile uint32_t *)(lk_uptr)distributor.base;
    d[(0x180+bank)/4]=bit; /* GICD_ICENABLER: W1C, only this SPI. */
#if defined(__aarch64__)
    __asm__ volatile("dsb sy":::"memory");
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
    for(unsigned spins=0;spins<100000;++spins){
        if(!(d[0]&0x80000000U))return (d[(0x100+bank)/4]&bit)?-1:0;
    }
    return -1;
}

int yukino_gic_mask_unhandled_spi(unsigned irq)
{
    if(irq<32||irq>=1020)return -1;
    int error=yukino_gic_mask_spi(irq);
    static unsigned logged;
    if(__atomic_fetch_add(&logged,1,__ATOMIC_RELAXED)<8){
        extern void pearl_usb_console_write(const char *,int) __attribute__((weak));
        char line[96];
        int n=snprintf(line,sizeof(line),"YukinoXNU: unregistered GIC SPI INTID=%u mask rc=%d\n",irq,error);
        if(pearl_usb_console_write&&n>0&&(unsigned)n<sizeof(line))pearl_usb_console_write(line,n);
    }
    return error;
}

static void selftest_timer(timer_call_param_t unused0, timer_call_param_t unused1)
{
    (void)unused0; (void)unused1;
    ++selftest_callbacks;
}

extern void yukino_cpu_record_stage(unsigned, unsigned);

void yukino_gic_init(void)
{
    int this_cpu = cpu_number();
    if (this_cpu >= 0 && this_cpu < MAX_CPUS)
        yukino_cpu_record_stage(this_cpu, 21);
    if (!distributor.base) {
        DTEntry node;
        const void *value;
        unsigned size;
        if (SecureDTLookupEntry(NULL, "/arm-io/gic", &node) != kSuccess ||
            SecureDTGetProperty(node, "reg", &value, &size) != kSuccess || size != 32)
            panic("YukinoXNU: missing GICv3 ADT resources");
        const uint64_t *reg = value;
        uint64_t soc = pe_arm_get_soc_base_phys();
        if (!soc || reg[0] > UINT64_MAX - soc || reg[2] > UINT64_MAX - soc ||
            reg[1] < 0x10000 || reg[1] > 0x1000000 || reg[3] < 0x20000 || reg[3] > 0x10000000 ||
            reg[1] > UINT64_MAX - soc - reg[0] || reg[3] > UINT64_MAX - soc - reg[2])
            panic("YukinoXNU: invalid GICv3 ADT windows");
        distributor = (struct lk_memory_range){ml_io_map(soc + reg[0], reg[1]), reg[1]};
        redistributors = (struct lk_memory_range){ml_io_map(soc + reg[2], reg[3]), reg[3]};
    }
    int stage = lk_gic_group1_init(distributor, redistributors, 27, 1);
    if (this_cpu >= 0 && this_cpu < MAX_CPUS)
        yukino_cpu_record_stage(this_cpu, 30 + stage);
    if (stage) panic("YukinoXNU: Group1 timer setup failed stage=%d", stage);
}

void yukino_send_ipi(unsigned long long affinity)
{
    unsigned aff0 = affinity & 255;
    if (aff0 >= 16) panic("YukinoXNU: SGI range selector unsupported");
    /* IRM=0: target the affinity group's listed PEs. IRM=1 excludes the
     * requesting PE, so the self-SGI from initCPU never arrived and every
     * secondary looked like an SGI timeout. */
    /* SGI number is ICC_SGI1R_EL1 bits [27:24].  The GIC setup enables
     * SGI1 (the Pearl shim's PEARL_IPI_SGI), so leaving this field zero
     * sends SGI0 and the secondary never clears SIGPdisabled. */
    uint64_t target = (((affinity >> 32) & 255) << 48) |
        (((affinity >> 16) & 255) << 32) | (((affinity >> 8) & 255) << 16) |
        (1ULL << 24) | (1ULL << aff0);
    __builtin_arm_dsb(DSB_ISHST);
    __builtin_arm_wsr64("ICC_SGI1R_EL1", target);
    __builtin_arm_isb(ISB_SY);
}

void yukino_send_self_ipi(void)
{ yukino_send_ipi(__builtin_arm_rsr64("MPIDR_EL1")); }

void yukino_gic_selftest(void)
{
    int enabled = 0;
    if (!PE_parse_boot_argn("yukino-irq-test", &enabled, sizeof(enabled)) || !enabled) return;
    if (!ml_get_interrupts_enabled()) panic("YukinoXNU: timer selftest needs IRQs enabled");
    /* Request real native timer callbacks instead of depending on incidental
     * scheduler ticks during console setup. The normal queue programs the
     * timer, and rtclock_intr must service each separate future deadline. */
    const volatile uint64_t *timer_events = &getCpuDatap()->cpu_stat.timer_cnt;
    uint64_t before = *timer_events;
    timer_call_data_t call;
    timer_call_setup(&call, selftest_timer, NULL);
    selftest_callbacks = 0;
    for (unsigned target = 1; target <= 3; ++target) {
        uint64_t fire, timeout;
        nanoseconds_to_deadline(1000000, &fire);
        nanoseconds_to_deadline(500000000, &timeout);
        timer_call_enter(&call, fire, TIMER_CALL_SYS_CRITICAL | TIMER_CALL_LOCAL);
        while (selftest_callbacks < target) {
            if (mach_absolute_time() >= timeout) {
                timer_call_cancel(&call);
                panic("YukinoXNU: XNU virtual timer IRQ selftest timed out events=%llu callbacks=%u",
                    *timer_events - before, selftest_callbacks);
            }
            __asm__ volatile("yield" ::: "memory");
        }
    }
    timer_call_cancel(&call);
    if (*timer_events - before < 3)
        panic("YukinoXNU: native timer callbacks did not traverse rtclock_intr");
    printf("YukinoXNU: XNU Group1 timer IRQ selftest PASS delivered>=3\n");
}

/* SMP self-test start: real scheduler binding, local timer queue and xcalls. */
typedef struct { uint32_t done, cpu; } SmpProbeReply;

static uint64_t smp_counter(void)
{
    uint64_t value;
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(value));
    return value;
}

static uint64_t smp_frequency(void)
{
    uint64_t value;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(value));
    return value;
}

static bool smp_wait(SmpProbeReply *reply, uint32_t expected)
{
    uint64_t start=smp_counter(), frequency=smp_frequency();
    if (frequency<1000 || frequency>1000000000) return false;
    for (unsigned spins=0; spins<20000000; ++spins) {
        if (__atomic_load_n(&reply->done,__ATOMIC_ACQUIRE)>=expected) return true;
        if (smp_counter()-start>frequency/2) return false;
        __asm__ volatile("yield" ::: "memory");
    }
    return false;
}

static void smp_echo(void *context)
{
    SmpProbeReply *reply=(SmpProbeReply *)context;
    reply->cpu=(uint32_t)cpu_number();
    __atomic_add_fetch(&reply->done,1,__ATOMIC_RELEASE);
}

static void smp_timer(timer_call_param_t context, timer_call_param_t unused)
{
    (void)unused;
    smp_echo(context);
}

static void smp_cross_call(unsigned target)
{
    SmpProbeReply reply={0,UINT32_MAX};
    unsigned from=(unsigned)cpu_number();
    kern_return_t result=cpu_xcall((int)target,smp_echo,&reply);
    if (result!=KERN_SUCCESS || !smp_wait(&reply,1) || reply.cpu!=target)
        panic("YukinoXNU: SMP xcall failed from=%u target=%u kr=%d reply=%u/%u",
            from,target,result,reply.done,reply.cpu);
    printf("YukinoXNU: SMP xcall from=%u to=%u PASS\n",from,target);
}

void yukino_smp_validate(const ml_topology_info_t *, processor_t *);
void yukino_smp_validate(const ml_topology_info_t *topology, processor_t *processors)
{
    unsigned boot=topology->boot_cpu->cpu_id;
    processor_t previous=thread_bind(processors[boot]);
    thread_block(THREAD_CONTINUE_NULL);
    if (cpu_number()!=(int)boot || !ml_get_interrupts_enabled())
        panic("YukinoXNU: SMP validation could not bind boot CPU");
    for (unsigned i=0; i<topology->num_cpus; ++i)
        if (i!=boot) smp_cross_call(i);
    uint64_t boot_frequency=smp_frequency();
    for (unsigned i=0; i<topology->num_cpus; ++i) {
        (void)thread_bind(processors[i]);
        thread_block(THREAD_CONTINUE_NULL);
        if (cpu_number()!=(int)i || !ml_get_interrupts_enabled() ||
            smp_frequency()!=boot_frequency)
            panic("YukinoXNU: SMP binding/IRQ/counter mismatch cpu=%u",i);
        cpu_data_t *data=getCpuDatap();
        uint64_t before=data->cpu_stat.timer_cnt;
        SmpProbeReply reply={0,UINT32_MAX};
        timer_call_data_t call;
        timer_call_setup(&call,smp_timer,&reply);
        for (unsigned step=1; step<=3; ++step) {
            uint64_t fire;
            clock_interval_to_deadline(1,NSEC_PER_MSEC,&fire);
            timer_call_enter(&call,fire,TIMER_CALL_SYS_CRITICAL | TIMER_CALL_LOCAL);
            if (!smp_wait(&reply,step) || reply.cpu!=i) {
                timer_call_cancel(&call);
                panic("YukinoXNU: SMP local timer failed cpu=%u callbacks=%u at=%u",
                    i,reply.done,reply.cpu);
            }
        }
        timer_call_cancel(&call);
        uint64_t events=data->cpu_stat.timer_cnt-before;
        if (events<3) panic("YukinoXNU: SMP timer IRQ accounting failed cpu=%u",i);
        if (i!=boot) smp_cross_call(boot);
        printf("YukinoXNU: SMP scheduler/timer cpu=%u callbacks=%u irq_delta=%llu freq=%llu PASS\n",
            i,reply.done,(unsigned long long)events,(unsigned long long)boot_frequency);
    }
    (void)thread_bind(previous);
    thread_block(THREAD_CONTINUE_NULL);
    printf("YukinoXNU: SMP selftest PASS cpus=%u timers=3/CPU xcalls=bidirectional\n",
        topology->num_cpus);
}
/* SMP self-test end. */
