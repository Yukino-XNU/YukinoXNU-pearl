/* SPDX-License-Identifier: MIT */
#include <libkern/libkern.h>
#include <mach/vm_prot.h>
#include <mach/vm_types.h>
#include <pexpert/pexpert.h>
#include <vm/memory_types.h>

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

static const unsigned domain_offsets[] = { 0x3c10U, 0x3d30U, 0x3e50U };

void pearl_cpufreq_probe(void);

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
