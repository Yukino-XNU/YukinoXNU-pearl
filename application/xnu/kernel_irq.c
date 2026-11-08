#include <lk/gic.h>
#include <lk/xnu_irq.h>
#include <arm/cpu_data.h>
#include <arm/cpu_data_internal.h>
#include <kern/clock.h>
#include <kern/debug.h>
#include <kern/misc_protos.h>
#include <kern/timer_call.h>
#include <machine/machine_routines.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <pexpert/arm/protos.h>
#include <pexpert/device_tree.h>

static struct lk_memory_range distributor, redistributors;
static volatile unsigned selftest_callbacks;

static void selftest_timer(timer_call_param_t unused0, timer_call_param_t unused1)
{
    (void)unused0; (void)unused1;
    ++selftest_callbacks;
}

extern volatile uint32_t yukino_cpu_stage[];

void yukino_gic_init(void)
{
    int this_cpu = cpu_number();
    if (this_cpu >= 0 && this_cpu < MAX_CPUS)
        __atomic_store_n(&yukino_cpu_stage[this_cpu], 21, __ATOMIC_RELEASE);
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
        __atomic_store_n(&yukino_cpu_stage[this_cpu], 30 + stage, __ATOMIC_RELEASE);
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
