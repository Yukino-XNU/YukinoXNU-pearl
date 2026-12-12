/* SPDX-License-Identifier: MIT */
#include <libkern/libkern.h>
#include <mach/vm_prot.h>
#include <mach/vm_types.h>
#include <pexpert/pexpert.h>
#include <vm/memory_types.h>

#if defined(KERNEL) || defined(MACH_KERNEL_PRIVATE)
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <string.h>
extern void pearl_sched_sample_cluster(unsigned first_cpu, unsigned last_cpu,
    unsigned *busy_out, unsigned *total_out, unsigned *max_pri_out);
#endif

extern vm_offset_t io_map(vm_map_offset_t, vm_size_t, unsigned int, vm_prot_t, bool);
extern void ml_io_unmap(vm_offset_t, vm_size_t);

/* Pearl's live DT places all three cpufreq-hw windows in this 16 KiB page. */
#define CPUFREQ_PAGE 0x118000UL
#define CPUFREQ_PAGE_SIZE 0x4000U
#define CPUFREQ_LUT_ROWS 32U
#define CPUFREQ_LUT_FREQ_MASK 0xfffU
#define CPUFREQ_ENABLE 0x84U
#define CPUFREQ_REQUEST 0x88U
#define CPUFREQ_STATUS 0x8cU

#define CPUFREQ_DOMAINS 3U
#define CPUFREQ_TICK_MS 25U
#define CPUFREQ_HOLD_TICKS 6U

static const unsigned domain_offsets[CPUFREQ_DOMAINS] = { 0x3c10U, 0x3d30U, 0x3e50U };

void pearl_cpufreq_probe(void);
void pearl_cpufreq_lock_max(void);
unsigned pearl_cpufreq_target_opp(unsigned domain, unsigned opp_count,
    unsigned cur_opp, unsigned load_pct, unsigned max_pri, unsigned *hold_ticks);

/* Pure 3-cluster DVFS policy (0 = max freq, opp_count-1 = min freq).
 * Boosts immediately on interactive/UI priority or high load; steps down
 * smoothly after hold_ticks expires to avoid UI frame-time dips. */
unsigned
pearl_cpufreq_target_opp(unsigned domain, unsigned opp_count,
    unsigned cur_opp, unsigned load_pct, unsigned max_pri, unsigned *hold_ticks)
{
    if (opp_count <= 1U) {
        return 0U;
    }
    unsigned max_idx = opp_count - 1U;
    if (cur_opp > max_idx) {
        cur_opp = max_idx;
    }
    unsigned want = max_idx;
    bool boost = false;
    if (domain == 2U) {
        /* Prime A78 (cpu7): instant top OPP on foreground/UI or >=55% load. */
        if (max_pri >= 47U || load_pct >= 55U) {
            want = 0U;
            boost = true;
        } else if (max_pri >= 37U || load_pct >= 30U) {
            want = opp_count / 4U;
            boost = true;
        } else if (load_pct >= 10U) {
            want = (max_idx * (100U - load_pct)) / 100U;
        }
    } else if (domain == 1U) {
        /* Big A78 (cpu4..6): instant top OPP on user-initiated/UI or >=60% load. */
        if (max_pri >= 37U || load_pct >= 60U) {
            want = 0U;
            boost = true;
        } else if (load_pct >= 35U) {
            want = opp_count / 4U;
            boost = true;
        } else if (load_pct >= 10U) {
            want = (max_idx * (100U - load_pct)) / 100U;
        }
    } else {
        /* Little A55 (cpu0..3): proportional scaling across full LUT. */
        if (load_pct >= 75U) {
            want = 0U;
            boost = true;
        } else if (load_pct >= 15U) {
            want = (max_idx * (100U - load_pct)) / 100U;
        }
    }
    if (want > max_idx) {
        want = max_idx;
    }
    if (boost && hold_ticks) {
        *hold_ticks = CPUFREQ_HOLD_TICKS;
    }
    if (want <= cur_opp) {
        /* Ramp up immediately. */
        return want;
    }
    if (hold_ticks && *hold_ticks > 0U) {
        (*hold_ticks)--;
        return cur_opp;
    }
    /* Ramp down smoothly (at most 2 OPP steps per tick). */
    unsigned step = (want - cur_opp > 2U) ? 2U : (want - cur_opp);
    return cur_opp + step;
}

static void
log_domain(unsigned domain, const volatile uint32_t *registers)
{
    uint32_t enabled = registers[CPUFREQ_ENABLE / sizeof(*registers)];
    uint32_t status = registers[CPUFREQ_STATUS / sizeof(*registers)];
    if (enabled == UINT32_MAX || status == UINT32_MAX) {
        printf("PearlCPUFreq: domain=%u registers unavailable enable=%08x status=%08x\n",
            domain, enabled, status);
        return;
    }

    /* The vendor driver stops at a repeated frequency. Preserve LUT order
     * so the printed positions are the same indices used by PERF_STATE. */
    unsigned table[CPUFREQ_LUT_ROWS];
    unsigned count = 0;
    for (; count < CPUFREQ_LUT_ROWS; ++count) {
        uint32_t row = registers[count];
        unsigned mhz = row & CPUFREQ_LUT_FREQ_MASK;
        if (row == UINT32_MAX || !mhz) {
            printf("PearlCPUFreq: domain=%u LUT unavailable row=%u raw=%08x enable=%08x status=%08x\n",
                domain, count, row, enabled, status);
            return;
        }
        if (count && mhz == table[count - 1]) {
            break;
        }
        table[count] = mhz;
    }

    uint32_t request = registers[CPUFREQ_REQUEST / sizeof(*registers)];
    /* PERF_STATE holds the requested OPP index. Frequency changes, gating
     * and thermal caps need separate measurements of the running clock. */
    if ((enabled & status & 1U) && request < count) {
        printf("PearlCPUFreq: domain=%u enable=%08x status=%08x request-opp=%u request-mhz=%u\n",
            domain, enabled, status, request, table[request]);
    } else {
        printf("PearlCPUFreq: domain=%u enable=%08x status=%08x request-raw=%08x request unavailable\n",
            domain, enabled, status, request);
    }

    /* At most four MHz digits plus a separator per LUT row. */
    char frequencies[CPUFREQ_LUT_ROWS * 5 + 1];
    size_t length = 0;
    for (unsigned i = 0; i < count; ++i) {
        length += (size_t)snprintf(frequencies + length, sizeof(frequencies) - length,
            "%s%u", i ? " " : "", table[i]);
    }
    printf("PearlCPUFreq: domain=%u opp-count=%u lut-mhz=%s\n", domain, count, frequencies);
}

#if defined(KERNEL) || defined(MACH_KERNEL_PRIVATE)
struct pearl_cpufreq_domain {
    unsigned first_cpu;
    unsigned last_cpu;
    unsigned count;
    unsigned table[CPUFREQ_LUT_ROWS];
    unsigned cur_opp;
    unsigned ewma_load;
    unsigned last_pri;
    unsigned hold_ticks;
    bool ready;
};

static vm_offset_t g_cpufreq_page;
static struct pearl_cpufreq_domain g_cpufreq_domains[CPUFREQ_DOMAINS] = {
    { .first_cpu = 0U, .last_cpu = 3U },
    { .first_cpu = 4U, .last_cpu = 6U },
    { .first_cpu = 7U, .last_cpu = 7U },
};
/* 0 = off, 1 = auto (dynamic 3-cluster DVFS), 2 = lock max, 3 = manual opp */
static volatile int g_cpufreq_mode = 1;
static unsigned g_cpufreq_started;

static void
cpufreq_apply_opp(unsigned domain, unsigned opp)
{
    if (domain >= CPUFREQ_DOMAINS || !g_cpufreq_page || !g_cpufreq_domains[domain].ready) {
        return;
    }
    struct pearl_cpufreq_domain *d = &g_cpufreq_domains[domain];
    if (opp >= d->count) {
        opp = d->count - 1U;
    }
    if (opp == d->cur_opp) {
        return;
    }
    volatile uint32_t *r = (volatile uint32_t *)(g_cpufreq_page + domain_offsets[domain]);
    r[CPUFREQ_REQUEST / sizeof(*r)] = opp;
    __asm__ volatile("dsb sy" ::: "memory");
    d->cur_opp = opp;
}

static void
pearl_cpufreq_dvfs_thread(void *param __unused, wait_result_t wr __unused)
{
    for (;;) {
        uint64_t deadline;
        clock_interval_to_deadline(CPUFREQ_TICK_MS, NSEC_PER_MSEC, &deadline);
        (void)assert_wait_deadline((event_t)&g_cpufreq_domains, THREAD_UNINT, deadline);
        thread_block(THREAD_CONTINUE_NULL);

        int mode = __atomic_load_n(&g_cpufreq_mode, __ATOMIC_RELAXED);
        if (mode == 0 || mode == 3) {
            continue;
        }
        for (unsigned dom = 0U; dom < CPUFREQ_DOMAINS; ++dom) {
            struct pearl_cpufreq_domain *d = &g_cpufreq_domains[dom];
            if (!d->ready) {
                continue;
            }
            if (mode == 2) {
                cpufreq_apply_opp(dom, 0U);
                continue;
            }
            unsigned busy = 0U;
            unsigned total = 0U;
            unsigned max_pri = 0U;
            pearl_sched_sample_cluster(d->first_cpu, d->last_cpu, &busy, &total, &max_pri);
            unsigned sample_pct = total ? (busy * 100U) / total : 0U;
            d->ewma_load = (d->ewma_load * 3U + sample_pct) / 4U;
            d->last_pri = max_pri;
            unsigned next_opp = pearl_cpufreq_target_opp(dom, d->count, d->cur_opp,
                d->ewma_load, max_pri, &d->hold_ticks);
            cpufreq_apply_opp(dom, next_opp);
        }
    }
}

void
pearl_cpufreq_shell(const char *args, void (*out)(const char *))
{
    if (!out) {
        return;
    }
    while (args && *args == ' ') {
        args++;
    }
    if (args && !strcmp(args, "auto")) {
        __atomic_store_n(&g_cpufreq_mode, 1, __ATOMIC_RELAXED);
        out("OK cpufreq mode=auto\n");
        return;
    }
    if (args && !strcmp(args, "max")) {
        __atomic_store_n(&g_cpufreq_mode, 2, __ATOMIC_RELAXED);
        for (unsigned dom = 0U; dom < CPUFREQ_DOMAINS; ++dom) {
            cpufreq_apply_opp(dom, 0U);
        }
        out("OK cpufreq mode=max\n");
        return;
    }
    if (args && !strcmp(args, "off")) {
        __atomic_store_n(&g_cpufreq_mode, 0, __ATOMIC_RELAXED);
        out("OK cpufreq mode=off\n");
        return;
    }
    if (args && !strncmp(args, "opp ", 4)) {
        const char *p = args + 4;
        while (*p == ' ') p++;
        unsigned dom = 0U, opp = 0U;
        while (*p >= '0' && *p <= '9') { dom = dom * 10U + (unsigned)(*p++ - '0'); }
        while (*p == ' ') p++;
        while (*p >= '0' && *p <= '9') { opp = opp * 10U + (unsigned)(*p++ - '0'); }
        if (dom >= CPUFREQ_DOMAINS || !g_cpufreq_domains[dom].ready ||
            opp >= g_cpufreq_domains[dom].count) {
            out("ERR bad domain/opp\n");
            return;
        }
        __atomic_store_n(&g_cpufreq_mode, 3, __ATOMIC_RELAXED);
        cpufreq_apply_opp(dom, opp);
        char buf[96];
        snprintf(buf, sizeof(buf), "OK domain=%u opp=%u mhz=%u\n",
            dom, opp, g_cpufreq_domains[dom].table[opp]);
        out(buf);
        return;
    }
    char buf[256];
    int mode = __atomic_load_n(&g_cpufreq_mode, __ATOMIC_RELAXED);
    snprintf(buf, sizeof(buf), "cpufreq mode=%s (%d)\n",
        mode == 1 ? "auto" : mode == 2 ? "max" : mode == 3 ? "manual" : "off", mode);
    out(buf);
    for (unsigned dom = 0U; dom < CPUFREQ_DOMAINS; ++dom) {
        struct pearl_cpufreq_domain *d = &g_cpufreq_domains[dom];
        if (!d->ready) {
            snprintf(buf, sizeof(buf), "  domain=%u cpus=%u..%u unavailable\n",
                dom, d->first_cpu, d->last_cpu);
            out(buf);
            continue;
        }
        const volatile uint32_t *r = (const volatile uint32_t *)(g_cpufreq_page + domain_offsets[dom]);
        uint32_t hw_req = r[CPUFREQ_REQUEST / sizeof(*r)];
        unsigned mhz = (hw_req < d->count) ? d->table[hw_req] : 0U;
        snprintf(buf, sizeof(buf),
            "  domain=%u cpus=%u..%u opps=%u range=%u..%uMHz cur_opp=%u (%uMHz) load=%u%% pri=%u\n",
            dom, d->first_cpu, d->last_cpu, d->count,
            d->table[d->count - 1U], d->table[0], hw_req, mhz, d->ewma_load, d->last_pri);
        out(buf);
    }
}
#endif

/* Bring up 3-cluster cpufreq-hw domains and start dynamic DVFS (default)
 * or static max lock (cpufreq=2). Boot-arg cpufreq=0 leaves boot clocks untouched. */
void
pearl_cpufreq_lock_max(void)
{
#if defined(KERNEL) || defined(MACH_KERNEL_PRIVATE)
    if (__atomic_exchange_n(&g_cpufreq_started, 1U, __ATOMIC_ACQ_REL)) {
        return;
    }
    int mode = 1;
    if (PE_parse_boot_argn("cpufreq", &mode, sizeof(mode))) {
        if (mode < 0 || mode > 2) {
            mode = 1;
        }
    }
    __atomic_store_n(&g_cpufreq_mode, mode, __ATOMIC_RELAXED);
    if (mode == 0) {
        printf("PearlCPUFreqDVFS: disabled by boot-arg cpufreq=0\n");
        return;
    }
    g_cpufreq_page = io_map(CPUFREQ_PAGE, CPUFREQ_PAGE_SIZE, VM_WIMG_IO,
        VM_PROT_READ | VM_PROT_WRITE, true);
    if (!g_cpufreq_page) {
        printf("PearlCPUFreqDVFS: controller mapping failed\n");
        return;
    }
    unsigned ready_count = 0U;
    for (unsigned domain = 0U; domain < CPUFREQ_DOMAINS; ++domain) {
        struct pearl_cpufreq_domain *d = &g_cpufreq_domains[domain];
        volatile uint32_t *r = (volatile uint32_t *)(g_cpufreq_page + domain_offsets[domain]);
        uint32_t enabled = r[CPUFREQ_ENABLE / sizeof(*r)];
        uint32_t status = r[CPUFREQ_STATUS / sizeof(*r)];
        unsigned count = 0U;
        for (; count < CPUFREQ_LUT_ROWS; ++count) {
            uint32_t row = r[count];
            unsigned mhz = row & CPUFREQ_LUT_FREQ_MASK;
            if (row == UINT32_MAX || !mhz) {
                break;
            }
            if (count && mhz == d->table[count - 1U]) {
                break;
            }
            d->table[count] = mhz;
        }
        if (!count) {
            printf("PearlCPUFreqDVFS: domain=%u LUT unavailable enable=%08x status=%08x\n",
                domain, enabled, status);
            continue;
        }
        if ((enabled & status & 1U) == 0U) {
            uint32_t want = enabled | 1U;
            r[CPUFREQ_ENABLE / sizeof(*r)] = want;
            __asm__ volatile("dsb sy" ::: "memory");
            enabled = r[CPUFREQ_ENABLE / sizeof(*r)];
            status = r[CPUFREQ_STATUS / sizeof(*r)];
        }
        if ((enabled & status & 1U) == 0U) {
            printf("PearlCPUFreqDVFS: domain=%u disabled enable=%08x status=%08x\n",
                domain, enabled, status);
            continue;
        }
        d->count = count;
        d->ready = true;
        /* Start at max OPP (0) during boot for fast bringup. */
        r[CPUFREQ_REQUEST / sizeof(*r)] = 0U;
        __asm__ volatile("dsb sy" ::: "memory");
        d->cur_opp = 0U;
        d->hold_ticks = CPUFREQ_HOLD_TICKS;
        ready_count++;
        printf("PearlCPUFreqDVFS: domain=%u cpus=%u..%u opps=%u max=%uMHz min=%uMHz mode=%s\n",
            domain, d->first_cpu, d->last_cpu, count, d->table[0], d->table[count - 1U],
            mode == 1 ? "auto" : "max");
    }
    if (ready_count && mode == 1) {
        thread_t thread = THREAD_NULL;
        if (kernel_thread_start(pearl_cpufreq_dvfs_thread, NULL, &thread) == KERN_SUCCESS) {
            thread_deallocate(thread);
        } else {
            printf("PearlCPUFreqDVFS: governor thread start failed; staying at max OPP\n");
        }
    }
#else
    /* Host unit-test stub (no XNU kernel runtime). */
#endif
}

void
pearl_cpufreq_probe(void)
{
    int enabled = 0;
    static unsigned started;
    if (!(PE_parse_boot_argn("hw-freq-log", &enabled, sizeof(enabled)) ||
          PE_parse_boot_argn("freqlog", &enabled, sizeof(enabled))) || enabled != 1 ||
        __atomic_exchange_n(&started, 1, __ATOMIC_ACQ_REL)) {
        return;
    }

    vm_offset_t page = io_map(CPUFREQ_PAGE, CPUFREQ_PAGE_SIZE, VM_WIMG_IO, VM_PROT_READ, true);
    if (!page) {
        printf("PearlCPUFreq: controller mapping failed\n");
        return;
    }

    for (unsigned domain = 0; domain < sizeof(domain_offsets) / sizeof(domain_offsets[0]); ++domain) {
        log_domain(domain, (const volatile uint32_t *)(page + domain_offsets[domain]));
    }
    ml_io_unmap(page, CPUFREQ_PAGE_SIZE);
}
