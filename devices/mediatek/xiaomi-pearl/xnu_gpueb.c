/* SPDX-License-Identifier: GPL-2.0 */
/* MT6895 GPUEB one-shot power/ID probe.
 * Adapted from mt6895-mainline 904c3ce, gpueb_power.c/gpufreq_ipi.h,
 * the downstream gpueb_ipi.c/mtk-mbox.c transport, and Panthor GPU_ID.
 * Normal bring-up sends INIT(0) and POWER_CONTROL(6). An optional STACK
 * OPP request uses the shipping firmware's gpufreq mailbox before CSF starts.
 */
#include <libkern/libkern.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <mach/mach_time.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>
#include <stddef.h>
#include <lk/pearl_csf.h>
#include <lk/pearl_clock.h>

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
void pearl_gpueb_probe(unsigned);

#define EB_BASE 0x13c40000UL
#define EB_SIZE 0x22000UL
#define CTRL_BASE 0x13c62000UL
#define RPC_BASE 0x13f91000UL
#define SPM_BASE 0x1c001000UL
#define GPU_BASE 0x13000000UL
#define TOP_BASE 0x10000000UL
#define ACK 0xc0000000U
#define CHANNEL (1U << 1)
#define TX_OFFSET (0x1fd80U + 16U)
#define RX_OFFSET (0x1fd80U + 188U)
#define SHARED_BYTES 16384U
#define FREQ_BYTES 4096U
#define STATUS_BYTES 1024U
#define CMD_GET_FREQ_BY_IDX 1U
#define CMD_SET_LIMIT 5U
#define CMD_COMMIT 7U
#define CMD_GET_LIMIT_TABLE 12U
#define TARGET_GPU 1U
#define TARGET_STACK 2U
#define MAX_STACK_OPP 41
#define MIN_STACK_KHZ 219000
#define LIMIT_THERMAL_AP 2U
#define LIMIT_THERMAL_EB 3U
#define LIMIT_APIBOOST 9U
#define OPP_KEEP (-3)
#define OPP_RESET (-2)
#define TOP_KHZ 950000U
#define TRIAL_MS 90000U

struct eb_message {
    uint32_t command, target;
    union {
        int32_t result;
        int32_t oppidx;
        uint32_t power;
        struct {
            uint32_t limiter;
            int32_t ceiling, floor;
        } limit;
        struct {
            uint64_t status_base, debug_base;
            uint32_t status_size, debug_size;
        } memory;
    } u;
};
_Static_assert(sizeof(struct eb_message) == 32, "MT6895 eight-word IPI");
_Static_assert(offsetof(struct eb_message, u) == 8, "MT6895 union offset");
_Static_assert(offsetof(struct eb_message, u.memory.status_size) == 24,
    "MT6895 status/debug address layout");

struct eb_probe {
    vm_offset_t spm, rpc, eb, ctrl, shared;
    uint64_t shared_pa, stock_pa;
    int uncertain, firmware_profile, max_trial;
    vm_offset_t clock_pll, clock_top;
    uint64_t clock_next;
    unsigned clock_trace, clock_samples, clock_busy;
};

static uint32_t rd(vm_offset_t base, unsigned offset)
{
    return *(volatile uint32_t *)(base + offset);
}

static void barrier(void)
{
#if defined(__aarch64__)
    __asm__ volatile("dsb sy" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

static void wr(vm_offset_t base, unsigned offset, uint32_t value)
{
    *(volatile uint32_t *)(base + offset) = value;
    barrier();
}

static void pause_ms(struct eb_probe *p)
{
    uint64_t end;
    clock_interval_to_deadline(1, NSEC_PER_MSEC, &end);
    (void)assert_wait_deadline((event_t)p, THREAD_UNINT, end);
    thread_block(THREAD_CONTINUE_NULL);
}

static int domain_on(uint32_t con)
{
    /* ACKs, both power requests, reset released; isolation/clock gate clear. */
    return con != UINT32_MAX && (con & (ACK | 0x1fU)) == (ACK | 0xdU);
}

static int eb_powered(struct eb_probe *p)
{
    uint32_t a = rd(p->spm, 0xf3c), b = rd(p->spm, 0xf40);
    uint32_t con = rd(p->spm, 0xeb8);
    return a != UINT32_MAX && b != UINT32_MAX && (a & b & 2U) && domain_on(con);
}

static int gpu_powered(struct eb_probe *p)
{
    uint32_t a = rd(p->spm, 0xf3c), b = rd(p->spm, 0xf40);
    /* Pearl's shipping GPUEB, cd0c..ce76, controls MFG1 at MFGRPC+0x70.
     * AP SPM+0xebc mirrors ACK but retains AP request/iso/reset bits while
     * the EB owns it (xaga35: c0000112). Never use those AP bits as RPC
     * controls, or ignore the real RPC isolation/SRAM state. */
    uint32_t con = rd(p->rpc, 0x70);
    uint32_t mirror = rd(p->spm, 0xebc);
    return eb_powered(p) && a != UINT32_MAX && b != UINT32_MAX &&
        (a & b & 6U) == 6U && domain_on(con) && !(con & 0x1100U) &&
        mirror != UINT32_MAX && (mirror & ACK) == ACK && !(rd(p->rpc, 0x34) & 1U) &&
        !(rd(p->rpc, 0x48) & 0xf0000U);
}

static int gpu_off(struct eb_probe *p)
{
    uint32_t a = rd(p->spm, 0xf3c), b = rd(p->spm, 0xf40);
    uint32_t con = rd(p->rpc, 0x70);
    return a != UINT32_MAX && b != UINT32_MAX && !((a | b) & 4U) &&
        !(rd(p->spm, 0xebc) & ACK) &&
        con != UINT32_MAX && (con & (ACK | 0x1fU)) == 0x12U;
}

static void dump_words(struct eb_probe *p, const char *name, unsigned offset, unsigned count)
{
    if (!eb_powered(p)) return;
    for (unsigned i = 0; i < count; i += 4)
        printf("YukinoXNU: GPU G1 %s[%05x]=%08x %08x %08x %08x\n",
            name, offset + i * 4, rd(p->eb, offset + i * 4),
            rd(p->eb, offset + (i + 1) * 4), rd(p->eb, offset + (i + 2) * 4),
            rd(p->eb, offset + (i + 3) * 4));
}

static void snapshot(struct eb_probe *p, const char *stage)
{
    printf("YukinoXNU: GPU G1 %s AP_MFG1=%08x XPU=%08x/%08x\n", stage,
        rd(p->spm, 0xebc), rd(p->spm, 0xf3c), rd(p->spm, 0xf40));
    if (!eb_powered(p)) return;
    printf("YukinoXNU: GPU G1 %s RPC_MFG1=%08x clock=%08x protect=%08x footprint=%08x AXI=%08x TX/RX=%08x/%08x\n",
        stage, rd(p->rpc, 0x70), rd(p->rpc, 0x34), rd(p->rpc, 0x48),
        rd(p->eb, 0x1fd60), rd(p->eb, 0x20610), rd(p->ctrl, 0), rd(p->ctrl, 0x78));
    if (p->firmware_profile) {
        /* Read-only MCU SRAM globals, interpreted only after code identity
         * checks. No MCU address is dereferenced as an AP address. */
        dump_words(p, "fw-rx", 0x1d660, 8);
        dump_words(p, "fw-tx", 0x1d680, 8);
        dump_words(p, "fw-debug", 0x1d6a0, 4);
        dump_words(p, "fw-status", 0x1d730, 4);
    }
}

static int property(DTEntry node, const char *name, uint64_t *out, unsigned bytes)
{
    const void *value;
    unsigned length;
    if (SecureDTGetProperty(node, name, &value, &length) != kSuccess || length != bytes)
        return 0;
    memcpy(out, value, bytes);
    return 1;
}

static int handoff(struct eb_probe *p)
{
    DTEntry node, ram;
    const void *value;
    unsigned length;
    uint64_t h[6], owner[2], stock[2];
    static const char kind[] = "xiaomi,pearl-gpueb";
    if (SecureDTLookupEntry(NULL, "/yukino-gpu", &node) != kSuccess ||
        SecureDTGetProperty(node, "compatible", &value, &length) != kSuccess ||
        length != sizeof(kind) || memcmp(value, kind, length) ||
        !property(node, "handoff", h, sizeof(h)) ||
        !property(node, "owner-image", owner, sizeof(owner))) return 0;
    if (h[0] != 1 || h[2] != SHARED_BYTES || h[3] != FREQ_BYTES ||
        h[4] != 16 || h[5] != 188 || (h[1] & (SHARED_BYTES - 1)) ||
        h[1] < 0x40000000ULL || h[1] > 0x100000000ULL - SHARED_BYTES ||
        !owner[1] || owner[0] > UINT64_MAX - owner[1] ||
        h[1] < owner[0] || h[1] + SHARED_BYTES > owner[0] + owner[1]) return 0;

    if (p->max_trial && property(node, "stock-gpufreq", stock, sizeof(stock)) &&
        stock[1] == 0x200000 && !(stock[0] & (SHARED_BYTES - 1)) &&
        stock[0] >= 0x40000000ULL && stock[0] <= 0x100000000ULL - stock[1] &&
        (stock[0] + stock[1] <= owner[0] || owner[0] + owner[1] <= stock[0])) {
        p->stock_pa = stock[0];
    }
    /* LK's materialized Image, including this isolated BSS page, is reserved
     * before XNU extents are chosen. Independently reject any usable alias. */
    if (SecureDTLookupEntry(NULL, "/yukino-memory", &ram) != kSuccess ||
        SecureDTGetProperty(ram, "usable-ranges", &value, &length) != kSuccess ||
        !length || length % 16 || length > 160U * 16U) return 0;
    for (unsigned at = 0; at < length; at += 16) {
        uint64_t pair[2];
        memcpy(pair, (const unsigned char *)value + at, sizeof(pair));
        if (!pair[1] || pair[0] > UINT64_MAX - pair[1] ||
            (h[1] < pair[0] + pair[1] && pair[0] < h[1] + SHARED_BYTES)) return 0;
        if (p->stock_pa && p->stock_pa < pair[0] + pair[1] && pair[0] < p->stock_pa + stock[1])
            p->stock_pa = 0;
    }
    p->shared_pa = h[1];
    return 1;
}

static void status(struct eb_probe *p, uint32_t s[32])
{
    barrier();
    for (unsigned i = 0; i < 32; ++i) s[i] = rd(p->shared, i * 4);
    barrier();
}

static int valid_status(const uint32_t s[32])
{
    return s[2] > 0 && s[2] <= 256 && s[3] > 0 && s[3] <= 256 &&
        s[24] == 1 && s[27] <= 16;
}

static void log_status(const char *stage, const uint32_t s[32])
{
    printf("YukinoXNU: GPU G1 %s opp=%d/%d tables=%u/%u freq=%u/%u volt=%u/%u shaders=%08x power=%d control=%u\n",
        stage, (int32_t)s[0], (int32_t)s[1], s[2], s[3], s[4], s[5],
        s[6], s[7], s[26], (int32_t)s[27], s[24]);
}

static int idle(struct eb_probe *p)
{
    uint32_t tx = rd(p->ctrl, 0), rx = rd(p->ctrl, 0x78);
    return tx != UINT32_MAX && rx != UINT32_MAX && !((tx | rx) & CHANNEL);
}

static int exchange(struct eb_probe *p, struct eb_message *request, int32_t *result)
{
    struct eb_message reply;
    uint32_t words[8];
    uint64_t end;
    if (__atomic_load_n(&p->uncertain, __ATOMIC_ACQUIRE) || !eb_powered(p) || !idle(p)) {
        printf("YukinoXNU: GPU G1 command=%u unavailable/busy; no transmit\n", request->command);
        return 0;
    }
    memcpy(words, request, sizeof(words));
    for (unsigned i = 0; i < 8; ++i) wr(p->eb, TX_OFFSET + i * 4, words[i]);
    clock_interval_to_deadline(10000, NSEC_PER_MSEC, &end);
    __atomic_store_n(&p->uncertain, 1, __ATOMIC_RELEASE);
    wr(p->ctrl, 4, CHANNEL);
    printf("YukinoXNU: GPU G1 TX command=%u target=%u\n", request->command, request->target);
    dump_words(p, "mailbox-tx", TX_OFFSET, 8);
    for (;;) {
        if (!eb_powered(p)) break;
        uint32_t rx = rd(p->ctrl, 0x78);
        if (rx == UINT32_MAX) break;
        if (rx & CHANNEL) {
            /* Exact MTK polling order: W1C our receive bit, then copy reply.
             * No other channel bits, stale ACKs or mailbox slots are cleared. */
            wr(p->ctrl, 0x74, CHANNEL);
            for (unsigned i = 0; i < 8; ++i) words[i] = rd(p->eb, RX_OFFSET + i * 4);
            memcpy(&reply, words, sizeof(reply));
            printf("YukinoXNU: GPU G1 RX command=%u result=%d\n", reply.command, reply.u.result);
            dump_words(p, "mailbox-rx", RX_OFFSET, 8);
            if (reply.command != request->command) break;
            for (;;) {
                if (!eb_powered(p)) goto failed;
                uint32_t tx = rd(p->ctrl, 0);
                if (tx == UINT32_MAX) goto failed;
                if (!(tx & CHANNEL)) break;
                if (mach_absolute_time() >= end) goto failed;
                pause_ms(p);
            }
            if (!idle(p)) break;
            __atomic_store_n(&p->uncertain, 0, __ATOMIC_RELEASE);
            *result = reply.u.result;
            return 1;
        }
        if (mach_absolute_time() >= end) break;
        pause_ms(p);
    }
failed:
    printf("YukinoXNU: GPU G1 command=%u timeout/mismatch; channel abandoned, no retry\n", request->command);
    return 0;
}

static int wait_power(struct eb_probe *p, unsigned expected, int require_gpu)
{
    uint32_t s[32];
    uint64_t end;
    clock_interval_to_deadline(500, NSEC_PER_MSEC, &end);
    do {
        status(p, s);
        uint32_t any = 0;
        for (unsigned i = 0; i < 32; ++i) any |= s[i];
        /* GPU MMIO needs a confirmed power reference and RPC state, not a
         * working DRAM DMA mapping. Mainline also permits POWER_CONTROL
         * without published status. A nonzero corrupt/foreign table still
         * refuses access. Zero status alone grants no DMA ownership; G3
         * separately validates a dedicated LK-owned firmware/AS0 arena. */
        if ((!any || (valid_status(s) && s[27] == expected)) && eb_powered(p) &&
            (!require_gpu || gpu_powered(p)) &&
            (expected || gpu_off(p))) {
            log_status(any ? "status-confirmed" : "status-unpublished; MMIO-only", s);
            return 1;
        }
        if (mach_absolute_time() >= end) break;
        pause_ms(p);
    } while (1);
    log_status("unconfirmed", s);
    printf("YukinoXNU: GPU G1 power-unconfirmed MFG0=%08x MFG1=%08x status=%08x/%08x protection=%08x\n",
        rd(p->spm, 0xeb8), rd(p->spm, 0xebc), rd(p->spm, 0xf3c), rd(p->spm, 0xf40),
        eb_powered(p) ? rd(p->rpc, 0x48) : UINT32_MAX);
    return 0;
}

static int core_wait(struct eb_probe *p, vm_offset_t gpu, unsigned off,
    uint32_t mask, uint32_t value, unsigned milliseconds)
{
    uint64_t end;
    clock_interval_to_deadline(milliseconds, NSEC_PER_MSEC, &end);
    do {
        if (!gpu_powered(p)) return 0;
        uint32_t v = rd(gpu, off);
        if (v != UINT32_MAX && (v & mask) == value) return 1;
        if (mach_absolute_time() >= end) return 0;
        pause_ms(p);
    } while (1);
}

static int core_probe(struct eb_probe *p, vm_offset_t gpu, unsigned level)
{
    static const unsigned offsets[] = {
        0x4, 0x8, 0xc, 0x10, 0x14, 0x18, 0x1c, 0x34, 0x3c, 0x40, 0x44,
        0x48, 0xa0, 0xac, 0x100, 0x104, 0x110, 0x114, 0x120, 0x124,
        0x140, 0x144, 0x150, 0x154, 0x160, 0x164, 0x300, 0x304,
        0x700, 0x704, 0xe00, 0xe04,
    };
    if (!gpu_powered(p)) return 0;
    uint32_t id = rd(gpu, 0);
    printf("YukinoXNU: GPU G1 GPU_ID=%08x arch=%u product=%u\n", id, id >> 28, (id >> 16) & 15);
    if (!id || id == UINT32_MAX) return 0;
    for (unsigned i = 0; i < sizeof(offsets) / sizeof(offsets[0]); ++i) {
        if (!gpu_powered(p)) return 0;
        printf("YukinoXNU: GPU G1 capability[%03x]=%08x\n", offsets[i], rd(gpu, offsets[i]));
    }
    if (level < 3 || (id >> 28) != 10 || ((id >> 16) & 15) != 7 ||
        !gpu_powered(p)) return 0;
    /* No external GPU owner or MCU work may be destroyed by this test.
     * MCU_STATUS=0 is disabled; any other value is treated as owned. */
    if (rd(gpu, 0x704) || rd(gpu, 0x140) || rd(gpu, 0x144) ||
        rd(gpu, 0x150) || rd(gpu, 0x154) || rd(gpu, 0x160) || rd(gpu, 0x164) ||
        rd(gpu, 0x120) != 1 || rd(gpu, 0x124)) {
        printf("YukinoXNU: GPU G2 active/unsupported core state; reset refused\n");
        return 0;
    }
    wr(gpu, 0x28, 0); /* Poll GPU IRQ; no interrupt handler installed. */
    wr(gpu, 0x24, 1U << 8);
    wr(gpu, 0x30, 0x101); /* Panthor GPU_SOFT_RESET, arch 10. */
    if (!core_wait(p, gpu, 0x20, 1U << 8, 1U << 8, 100)) {
        printf("YukinoXNU: GPU G2 reset timeout/power lost\n");
        return 0;
    }
    wr(gpu, 0x24, 1U << 8);
    printf("YukinoXNU: GPU G2 soft reset completed\n");
    if (!core_wait(p, gpu, 0x220, 1, 0, 20) || !gpu_powered(p)) return 0;
    wr(gpu, 0x304, 31); /* Noncoherent; no GPU DMA in this diagnostic. */
    wr(gpu, 0x1a0, 1);
    wr(gpu, 0x1a4, 0);
    int ready = core_wait(p, gpu, 0x160, 1, 1, 20);
    printf("YukinoXNU: GPU G2 L2 power-on confirmed=%u\n", ready);
    if (!core_wait(p, gpu, 0x220, 1, 0, 20) || !gpu_powered(p)) return 0;
    wr(gpu, 0x1e0, 1);
    wr(gpu, 0x1e4, 0);
    int off = core_wait(p, gpu, 0x160, 1, 0, 20);
    printf("YukinoXNU: GPU G2 L2 power-off confirmed=%u; no MCU/DMA/jobs\n", off);
    return ready && off;
}

/* This observes the configured PLLs and their selected parent clocks.
 * It does not set up a frequency meter or write to the clock controller. */
static void observe_clocks(struct eb_probe *p)
{
    if(!p->clock_trace || __atomic_exchange_n(&p->clock_busy,1,__ATOMIC_ACQUIRE))return;
    if(p->clock_samples>=256 || __atomic_load_n(&p->uncertain, __ATOMIC_ACQUIRE) ||
        !gpu_powered(p) || mach_absolute_time()<p->clock_next)goto done;
    clock_interval_to_deadline(2000,NSEC_PER_MSEC,&p->clock_next);
    ++p->clock_samples;
    if(!p->clock_pll)p->clock_pll=ml_io_map(PEARL_CLOCK_PLL_BASE,PEARL_CLOCK_PLL_BYTES);
    if(!p->clock_pll || !gpu_powered(p))goto done;
    barrier();
    uint32_t gpu_con0=rd(p->clock_pll,PEARL_CLOCK_GPU_CON0);
    uint32_t gpu_con1=rd(p->clock_pll,PEARL_CLOCK_GPU_CON1);
    if(!gpu_powered(p))goto done;
    uint32_t stack_con0=rd(p->clock_pll,PEARL_CLOCK_STACK_CON0);
    uint32_t stack_con1=rd(p->clock_pll,PEARL_CLOCK_STACK_CON1);
    uint32_t mux4=p->clock_top ? rd(p->clock_top,0x50):UINT32_MAX;
    uint32_t mux5=p->clock_top ? rd(p->clock_top,0x60):UINT32_MAX;
    uint32_t mux30=p->clock_top ? rd(p->clock_top,0x1f0):UINT32_MAX;
    barrier();
    if(!gpu_powered(p))goto done;
    printf("PearlFreq: sample=%u pll-khz=%u/%u con0=%08x/%08x con1=%08x/%08x mux=%08x/%08x/%08x\n",
        p->clock_samples,pearl_clock_pll_khz(gpu_con1),pearl_clock_pll_khz(stack_con1),
        gpu_con0,stack_con0,gpu_con1,stack_con1,mux4,mux5,mux30);
done:
    __atomic_store_n(&p->clock_busy,0,__ATOMIC_RELEASE);
}
static int csf_powered(void *cookie)
{
    struct eb_probe *p=cookie;
    if(!gpu_powered(p))return 0;
    if(!p->clock_trace)return 1;
    observe_clocks(p);
    return gpu_powered(p);
}
static void csf_pause(void *cookie) { pause_ms(cookie); }

static int power_command(struct eb_probe *p, unsigned on, int32_t *result)
{
    struct eb_message msg = {0};
    msg.command = 6;
    msg.u.power = on;
    return exchange(p, &msg, result);
}

/* Match the vendor GPUPPM debug ABI, including the two enable fields. */
struct limit_entry {
    uint32_t id;
    char name[20];
    uint32_t priority;
    int32_t ceiling;
    uint32_t ceiling_enabled;
    int32_t floor;
    uint32_t floor_enabled;
};
_Static_assert(sizeof(struct limit_entry) == 44, "MT6895 GPUPPM limit ABI");
_Static_assert(STATUS_BYTES + (LIMIT_APIBOOST + 1) * sizeof(struct limit_entry) <= FREQ_BYTES,
    "GPUPPM limiter entries fit the debug buffer");

static int max_freq_confirmed(struct eb_probe *p, unsigned target)
{
    struct eb_message request = {.command = CMD_GET_FREQ_BY_IDX, .target = target};
    int32_t result;
    return exchange(p, &request, &result) && result == TOP_KHZ;
}

static struct limit_entry load_limit_entry(struct eb_probe *p, unsigned index)
{
    uint32_t words[sizeof(struct limit_entry) / sizeof(uint32_t)];
    unsigned offset = STATUS_BYTES + index * sizeof(struct limit_entry);
    for (unsigned i = 0; i < sizeof(words) / sizeof(words[0]); ++i)
        words[i] = rd(p->shared, offset + i * sizeof(words[0]));
    struct limit_entry entry;
    memcpy(&entry, words, sizeof(entry));
    return entry;
}

static int read_boost_floor(struct eb_probe *p, int *floor, int preflight)
{
    struct eb_message request = {.command = CMD_GET_LIMIT_TABLE, .target = TARGET_STACK};
    int32_t result;
    if (!exchange(p, &request, &result) || result != 0) return 0;
    struct limit_entry boost = load_limit_entry(p, LIMIT_APIBOOST);
    if (boost.id != LIMIT_APIBOOST || memcmp(boost.name, "APIBOOST", sizeof("APIBOOST")) ||
        boost.priority != 4 || boost.floor_enabled != 1 || boost.floor < -1 || boost.floor > 41)
        return 0;
    if (preflight) {
        struct limit_entry ap = load_limit_entry(p, LIMIT_THERMAL_AP);
        struct limit_entry eb = load_limit_entry(p, LIMIT_THERMAL_EB);
        if (ap.id != LIMIT_THERMAL_AP || eb.id != LIMIT_THERMAL_EB || ap.priority <= boost.priority ||
            eb.priority <= boost.priority || ap.ceiling_enabled != 1 || eb.ceiling_enabled != 1 ||
            ap.ceiling < -1 || ap.ceiling > 0 || eb.ceiling < -1 || eb.ceiling > 0)
            return 0;
    }
    *floor = boost.floor;
    return 1;
}

static int set_boost_floor(struct eb_probe *p, int floor)
{
    struct eb_message request = {
        .command = CMD_SET_LIMIT, .target = TARGET_STACK,
        .u.limit = {LIMIT_APIBOOST, OPP_KEEP, floor},
    };
    int32_t result;
    return exchange(p, &request, &result) && result == 0;
}

static void trial_wait(struct eb_probe *p, unsigned ms)
{
    uint64_t deadline;
    clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
    (void)assert_wait_deadline((event_t)p, THREAD_UNINT, deadline);
    thread_block(THREAD_CONTINUE_NULL);
}

static void max_frequency_trial(struct eb_probe *p)
{
    int prior, current;
    if (!gpu_powered(p) || !max_freq_confirmed(p, TARGET_GPU) ||
        !max_freq_confirmed(p, TARGET_STACK) || !read_boost_floor(p, &prior, 1)) {
        printf("PearlGMax: preflight unavailable; floor unchanged\n");
        return;
    }
    if (prior == 0) {
        printf("PearlGMax: boost floor already at top OPP; floor unchanged\n");
        return;
    }
    if (set_boost_floor(p, 0) && read_boost_floor(p, &current, 0) && current == 0) {
        printf("PearlGMax: top OPP floor confirmed; thermal limits retained; window-ms=%u\n", TRIAL_MS);
        trial_wait(p, TRIAL_MS);
    } else {
        printf("PearlGMax: top OPP floor unconfirmed; ending trial\n");
    }
    if (set_boost_floor(p, prior < 0 ? OPP_RESET : prior) &&
        read_boost_floor(p, &current, 0) && current == prior) {
        printf("PearlGMax: original boost floor restored=%d\n", prior);
    } else {
        printf("PearlGMax: restore unconfirmed; inspect transport and reboot to end trial\n");
    }
}

/* xaga sends CMD_COMMIT on the native power reference before starting CSF.
 * Query Pearl's own STACK table first; its index-to-frequency mapping differs. */
static int request_stack_opp(struct eb_probe *p, int opp)
{
    if (!gpu_powered(p)) return 0;
    struct eb_message request = {
        .command = CMD_GET_FREQ_BY_IDX, .target = TARGET_STACK, .u.oppidx = opp,
    };
    int32_t khz, result;
    if (!exchange(p, &request, &khz) || khz < MIN_STACK_KHZ || khz > (int32_t)TOP_KHZ) {
        printf("PearlGPU: STACK OPP %d unavailable; no commit\n", opp);
        return gpu_powered(p);
    }
    if (!gpu_powered(p)) return 0;
    request.command = CMD_COMMIT;
    if (!exchange(p, &request, &result)) {
        /* An in-flight voltage/clock change must settle before CSF starts. */
        if (__atomic_load_n(&p->uncertain, __ATOMIC_ACQUIRE)) {
            printf("PearlGPU: STACK OPP %d transition unconfirmed; CSF not started\n", opp);
            return 0;
        }
        return gpu_powered(p);
    }
    printf("PearlGPU: STACK OPP %d table-khz=%d COMMIT result=%d\n", opp, khz, result);
    if (result == 0 && gpu_powered(p)) {
        uint32_t s[32];
        status(p, s);
        if (valid_status(s)) log_status("after STACK commit", s);
    }
    return gpu_powered(p);
}

static vm_offset_t map_pristine_shared(uint64_t physical, unsigned bytes)
{
    vm_offset_t page = ml_io_map((vm_offset_t)physical, SHARED_BYTES);
    if (!page) return 0;
    for (unsigned off = 0; off < bytes; off += 4) {
        if (rd(page, off)) return 0;
    }
    return page;
}

void pearl_gpueb_probe(unsigned level)
{
    /* Level9 transfers this callback context to a persistent native driver. */
    static struct eb_probe p;
    static unsigned started;
    if (__atomic_exchange_n(&started,1,__ATOMIC_ACQ_REL)) return;
    struct eb_message init = {0};
    uint32_t s[32];
    int32_t result;
    int acquired = 0;
    int stack_opp = -1;
    if (level == 9 && PE_parse_boot_argn("mali_opp", &stack_opp, sizeof(stack_opp))) {
        if (stack_opp < 0 || stack_opp > MAX_STACK_OPP) {
            printf("PearlGPU: invalid STACK OPP %d; no commit\n", stack_opp);
            stack_opp = -1;
        }
    } else {
        stack_opp = -1;
    }
    PE_parse_boot_argn("gmax", &p.max_trial, sizeof(p.max_trial));
    p.max_trial = p.max_trial == 1 && level == 9 && stack_opp < 0;
    printf("YukinoXNU: GPU G1 MT6895 level=%u INIT -> POWER_ON -> capabilities/G2 -> POWER_OFF\n", level);
    if (!handoff(&p)) {
        printf("YukinoXNU: GPU G1 LK-owned shared page missing/overlaps usable RAM; no writes\n");
        return;
    }
    int trace=0;
    PE_parse_boot_argn("hw-freq-log",&trace,sizeof(trace));
    p.clock_trace=trace==1;
    p.spm = ml_io_map(SPM_BASE, 0x1000);
    if (!p.spm || !eb_powered(&p)) {
        printf("YukinoXNU: GPU G1 MFG0 not accessible; no RPC/GPUEB access\n");
        return;
    }
    p.rpc = ml_io_map(RPC_BASE, 0x1000);
    if (!p.rpc || rd(p.rpc, 0x34) == UINT32_MAX) return;
    printf("YukinoXNU: GPU G1 RPC clock=%08x protection=%08x\n", rd(p.rpc, 0x34), rd(p.rpc, 0x48));
    p.eb = ml_io_map(EB_BASE, EB_SIZE);
    p.ctrl = ml_io_map(CTRL_BASE, 0x1000);
    if (!p.eb || !p.ctrl || !eb_powered(&p) || !idle(&p)) {
        printf("YukinoXNU: GPU G1 GPUEB mapping/channel unavailable; no writes\n");
        return;
    }
    printf("YukinoXNU: GPU G1 GPUEB irq=%08x axi=%08x wdt=%08x lpm=%08x gpufreq=%08x\n",
        rd(p.eb, 0x20300), rd(p.eb, 0x20610), rd(p.eb, 0x20618),
        rd(p.eb, 0x1fd30), rd(p.eb, 0x1fd60));
    uint32_t code0 = rd(p.eb, 0x7b38), code1 = rd(p.eb, 0xb694), code2 = rd(p.eb, 0xb624);
    p.firmware_profile = code0 == 0x804fb2efU && code1 == 0x13f90537U && code2 == 0x28236575U;
    printf("YukinoXNU: GPU G1 shipping firmware code profile=%u code=%08x/%08x/%08x (SRAM decoding only)\n",
        p.firmware_profile, code0, code1, code2);
    vm_offset_t top = ml_io_map(TOP_BASE, 0x1000);
    p.clock_top=top;
    if (top)
        printf("YukinoXNU: GPU G1 TOPCKGEN cfg4=%08x cfg5=%08x cfg30=%08x (read-only)\n",
            rd(top, 0x50), rd(top, 0x60), rd(top, 0x1f0));
    snapshot(&p, "before-init");
    if (p.max_trial && p.stock_pa && p.firmware_profile) {
        p.shared = map_pristine_shared(p.stock_pa, FREQ_BYTES);
        if (p.shared) {
            p.shared_pa = p.stock_pa;
            printf("PearlGMax: using live DT firmware reservation pa=%llx\n",
                (unsigned long long)p.stock_pa);
        }
    }
    if (p.max_trial && !p.shared) {
        p.max_trial = 0;
        printf("PearlGMax: stock reservation unavailable, nonempty or firmware unknown; floor unchanged\n");
    }
    if (!p.shared) p.shared = map_pristine_shared(p.shared_pa, SHARED_BYTES);
    if (!p.shared) {
        printf("YukinoXNU: GPU G1 shared page unavailable or not pristine; stopped\n");
        return;
    }
    /* After INIT, even on timeout, firmware may still retain these pointers.
     * Both backing ranges are excluded from XNU's usable RAM. */
    init.u.memory.status_base = p.shared_pa;
    init.u.memory.debug_base = p.shared_pa + STATUS_BYTES;
    init.u.memory.status_size = STATUS_BYTES;
    init.u.memory.debug_size = FREQ_BYTES - STATUS_BYTES;
    printf("YukinoXNU: GPU G1 shared=%llx size=%u status=%u TX/RX=16/188\n",
        (unsigned long long)p.shared_pa, FREQ_BYTES, STATUS_BYTES);
    if (!exchange(&p, &init, &result) || result != 0) return;
    snapshot(&p, "after-init");
    status(&p, s);
    log_status("initialized", s);
    /* The mainline client proceeds from INIT ACK to POWER_CONTROL without
     * waiting for a populated status table. xaga34 returned INIT=0 but left
     * this page zero. Permit delayed publication, while still refusing an
     * existing power owner, partial/invalid data or a domain already on.
     * Published status must remain valid after POWER_ON. An unpublished
     * zero table does not authorize memory access. Level4 has a separate
     * validated CSF firmware/arena contract and does not depend on this page.
     */
    uint32_t any = 0;
    for (unsigned i = 0; i < 32; ++i) any |= s[i];
    if ((any && (!valid_status(s) || s[27] != 0)) || !eb_powered(&p) || !gpu_off(&p)) {
        printf("YukinoXNU: GPU G1 initial owner/status/domain unconfirmed; POWER_ON refused\n");
        return;
    }
    if (!any)
        printf("YukinoXNU: GPU G1 INIT ACK confirmed; status publication checked after POWER_ON\n");
    if (!power_command(&p, 1, &result)) return;
    if (result != 1) {
        printf("YukinoXNU: GPU G1 unexpected power-on count=%d; ownership unconfirmed\n", result);
        return;
    }
    acquired = 1;
    snapshot(&p, "after-power-on");
    if (!wait_power(&p, 1, 1)) goto cleanup;
    status(&p, s);
    log_status("powered", s);
    if (gpu_powered(&p)) {
        vm_offset_t gpu = ml_io_map(GPU_BASE, 0x1000);
        if (gpu && gpu_powered(&p)) {
            int ready=core_probe(&p, gpu, level);
            if (level==9 && ready) {
                extern int pearl_native_start(int (*)(void *),void *);
                if (stack_opp >= 0 && !request_stack_opp(&p, stack_opp)) goto cleanup;
                int native=pearl_native_start(csf_powered,&p);
                printf("YukinoXNU: GPU G8 native result=%d (1 active;0 untouched;-1 retained)\n",native);
                if (native) {
                    printf("YukinoXNU: GPU G8 GPUEB reference retained for native lifetime\n");
                    if (native == 1 && p.max_trial) max_frequency_trial(&p);
                    return;
                }
            } else if (level>=4 && ready) {
                int csf=pearl_csf_probe(level,csf_powered,csf_pause,&p);
                printf("YukinoXNU: GPU G%u result=%d (1 requested checks/cleanup pass;0 clean failure;-1 retained)\n",
                    level>=8?7U:level>=7?6U:level>=6?5U:level>=5?4U:3U,csf);
                if (csf<0) __atomic_store_n(&p.uncertain, 1, __ATOMIC_RELEASE);
            }
        }
    }
cleanup:
    if (acquired && !__atomic_load_n(&p.uncertain, __ATOMIC_ACQUIRE)) {
        if (!power_command(&p, 0, &result) || result != 0 || !wait_power(&p, 0, 0)) {
            printf("YukinoXNU: GPU G1 power-off unconfirmed; no retries\n");
            return;
        }
        printf("YukinoXNU: GPU G1 power-off MFG1=%08x status=%08x/%08x\n",
            rd(p.spm, 0xebc), rd(p.spm, 0xf3c), rd(p.spm, 0xf40));
        snapshot(&p, "after-power-off");
    }
    if (__atomic_load_n(&p.uncertain, __ATOMIC_ACQUIRE))
        printf("YukinoXNU: GPU G1 stopped with uncertain transport/CSF cleanup; reference retained\n");
    else if (level>=8)
        printf("YukinoXNU: GPU G1/G7 probe finished; see G7 result for offscreen clear verification\n");
    else if (level>=7)
        printf("YukinoXNU: GPU G1/G6 probe finished; see G6 result for grid verification\n");
    else if (level>=6)
        printf("YukinoXNU: GPU G1/G5 probe finished; see G5 result for shader verification\n");
    else if (level>=4)
        printf("YukinoXNU: GPU G1/G3 done; no shader jobs submitted\n");
    else
        printf("YukinoXNU: GPU G1 done; no CSF firmware or jobs submitted\n");
}
