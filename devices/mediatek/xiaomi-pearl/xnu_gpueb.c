/* SPDX-License-Identifier: GPL-2.0 */
/* MT6895 GPUEB one-shot power/ID probe.
 * Adapted from mt6895-mainline 904c3ce, gpueb_power.c/gpufreq_ipi.h,
 * the downstream gpueb_ipi.c/mtk-mbox.c transport, and Panthor GPU_ID.
 * Only INIT(0) and POWER_CONTROL(6) are sent. No MT6993 magic/ACTIVE
 * messages, direct MTCMOS writes, OPP changes or CSF jobs are used. Level 3
 * adds a polled G610 soft reset and L2 cycle, with no external DMA memory.
 */
#include <libkern/libkern.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <mach/mach_time.h>
#include <pexpert/device_tree.h>
#include <stddef.h>
#include <lk/pearl_csf.h>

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

struct eb_message {
    uint32_t command, target;
    union {
        int32_t result;
        uint32_t power;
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
    uint64_t shared_pa;
    int uncertain, firmware_profile;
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
    uint64_t h[6], owner[2];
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
    if (p->uncertain || !eb_powered(p) || !idle(p)) {
        printf("YukinoXNU: GPU G1 command=%u unavailable/busy; no transmit\n", request->command);
        return 0;
    }
    memcpy(words, request, sizeof(words));
    for (unsigned i = 0; i < 8; ++i) wr(p->eb, TX_OFFSET + i * 4, words[i]);
    clock_interval_to_deadline(10000, NSEC_PER_MSEC, &end);
    p->uncertain = 1;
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
            p->uncertain = 0;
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

static int csf_powered(void *cookie) { return gpu_powered(cookie); }
static void csf_pause(void *cookie) { pause_ms(cookie); }

static int power_command(struct eb_probe *p, unsigned on, int32_t *result)
{
    struct eb_message msg = {0};
    msg.command = 6;
    msg.u.power = on;
    return exchange(p, &msg, result);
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
    printf("YukinoXNU: GPU G1 MT6895 level=%u INIT -> POWER_ON -> capabilities/G2 -> POWER_OFF\n", level);
    if (!handoff(&p)) {
        printf("YukinoXNU: GPU G1 LK-owned shared page missing/overlaps usable RAM; no writes\n");
        return;
    }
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
    if (top)
        printf("YukinoXNU: GPU G1 TOPCKGEN cfg4=%08x cfg5=%08x cfg30=%08x (read-only)\n",
            rd(top, 0x50), rd(top, 0x60), rd(top, 0x1f0));
    snapshot(&p, "before-init");
    p.shared = ml_io_map((vm_offset_t)p.shared_pa, SHARED_BYTES);
    if (!p.shared) return;
    for (unsigned off = 0; off < SHARED_BYTES; off += 4) {
        if (rd(p.shared, off)) {
            printf("YukinoXNU: GPU G1 shared page not pristine; stopped\n");
            return;
        }
    }
    /* The isolated LK page starts zero, is mapped Device, and never reused.
     * After INIT, even on timeout, firmware may still retain these pointers. */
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
                int native=pearl_native_start(csf_powered,&p);
                printf("YukinoXNU: GPU G8 native result=%d (1 active;0 untouched;-1 retained)\n",native);
                if (native) {
                    printf("YukinoXNU: GPU G8 GPUEB reference retained for native lifetime\n");
                    return;
                }
            } else if (level>=4 && ready) {
                int csf=pearl_csf_probe(level,csf_powered,csf_pause,&p);
                printf("YukinoXNU: GPU G%u result=%d (1 requested checks/cleanup pass;0 clean failure;-1 retained)\n",
                    level>=8?7U:level>=7?6U:level>=6?5U:level>=5?4U:3U,csf);
                if (csf<0) p.uncertain=1;
            }
        }
    }
cleanup:
    if (acquired && !p.uncertain) {
        if (!power_command(&p, 0, &result) || result != 0 || !wait_power(&p, 0, 0)) {
            printf("YukinoXNU: GPU G1 power-off unconfirmed; no retries\n");
            return;
        }
        printf("YukinoXNU: GPU G1 power-off MFG1=%08x status=%08x/%08x\n",
            rd(p.spm, 0xebc), rd(p.spm, 0xf3c), rd(p.spm, 0xf40));
        snapshot(&p, "after-power-off");
    }
    if (p.uncertain)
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
