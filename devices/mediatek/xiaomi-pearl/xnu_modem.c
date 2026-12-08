/* SPDX-License-Identifier: MIT
 *
 * Native MT6895 (gen98 / Xiaomi Pearl) cellular modem (MD1) driver for XNU.
 *
 * Implements:
 *   - Live FDT/ADT handoff (/yukino-modem) + LK ccci_tag_mem v2 parsing
 *   - UFS md1img_a (md1drdi) + nvram (1.5 MiB NVRAM cache) + RO ext4 (X/Y/Z)
 *   - MT6895 AOC2.5->AOC1.0 revert + SPM MTCMOS + infracfg_ao + topckgen + TF-A SMC
 *   - Dual-view CCIF SRAM ("nbtr" tail on AP & MD) + gen98 16-queue ringbufs
 *   - CCB 20-entry control page + HS1 -> AP Runtime Data -> HS2 -> READY
 *   - Kernel CCCI_RPC (GPIO/EINT/DTSI/TRNG/AMMS DRDI/0x400F 2-block "pearl"/SAR)
 *   - Kernel CCCI_FS (RAM overlay over RO ext4 protect1/protect2/nvdata + 3476B frag)
 *   - Single-owner AT (ch10/12 Q5) + MIPC (ch216/217 Q5) mailboxes + DPMAIF v3 poll
 *   - Interactive PEARL> USB CDC shell commands ("modem ...")
 */
#include <libkern/libkern.h>
#include <kern/kalloc.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <mach/mach_time.h>
#include <mach/vm_param.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>
#include <vm/memory_types.h>
#include <lk/ext4.h>
#include <lk/xnu_storage.h>
#include <lk/pearl_modem.h>
#include <lk/pearl_modem_proto.h>

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t, vm_size_t, unsigned int);
extern void ml_io_unmap(vm_offset_t, vm_size_t);
extern void delay_for_interval(uint32_t interval, uint32_t scale_factor);
extern void read_random(void *buffer, unsigned int numbytes);

/* ---- MT6895 SoC fixed MMIO bases ---- */
#define MT6895_TOPCKGEN_PHYS    0x10000000UL
#define MT6895_INFRACFG_PHYS    0x10001000UL
#define MT6895_GPIO_PHYS        0x10005000UL
#define MT6895_SPM_PHYS         0x1C001000UL
#define MT6895_AOC_PHYS         0x1C803000UL

/* CCIF registers (AP 0x10209000 / MD 0x1020a000) */
#define CCIF_CON                0x00U
#define CCIF_BUSY               0x04U
#define CCIF_START              0x08U
#define CCIF_TCHNUM             0x0CU
#define CCIF_RCHNUM             0x10U
#define CCIF_ACK                0x14U
#define CCIF_IRQ0_MASK          0x20U
#define CCIF_IRQ1_MASK          0x24U
#define CCIF_CHDATA             0x100U

/* TF-A SIP IDs */
#define MTK_SIP_CCCI_CONTROL    0xC2000505ULL
#define MTK_SIP_GET_RND         0xC200026AULL
#define MTK_TRNG_MAGIC          0x74726E67ULL
#define CCCI_REQ_POWER_CONFIG   6ULL
#define CCCI_REQ_FLIGHT_MODE    7ULL
#define MD_PWR_KERNEL_BOOT_UP   0ULL
#define MD_PWR_CHECK_FLAG       2ULL
#define MD_PWR_CHECK_DONE       3ULL
#define MD_PWR_BOOT_STATUS      4ULL

/* ---- Helpers ---- */

static inline uint32_t md_rd32(vm_offset_t base, uint32_t off)
{
    uint32_t v = *(volatile uint32_t *)(base + off);
    __asm__ volatile("dsb sy" ::: "memory");
    return v;
}

static inline void md_wr32(vm_offset_t base, uint32_t off, uint32_t v)
{
    *(volatile uint32_t *)(base + off) = v;
    __asm__ volatile("dsb sy" ::: "memory");
}

static void md_sleep_ms(uint32_t ms)
{
    delay_for_interval(ms, 1000U * NSEC_PER_USEC);
}

static uint32_t md_now_ms(void)
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return (uint32_t)(ns / 1000000ULL);
}

static void md_unmap_shared_ram(vm_offset_t addr, vm_size_t size)
{
    vm_offset_t base = trunc_page(addr);
    ml_io_unmap(base, round_page(addr + size) - base);
}

static uint64_t md_smc(uint64_t fid, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t out[4])
{
    register uint64_t x0 __asm__("x0") = fid;
    register uint64_t x1 __asm__("x1") = a1;
    register uint64_t x2 __asm__("x2") = a2;
    register uint64_t x3 __asm__("x3") = a3;
    register uint64_t x4 __asm__("x4") = 0;
    register uint64_t x5 __asm__("x5") = 0;
    register uint64_t x6 __asm__("x6") = 0;
    register uint64_t x7 __asm__("x7") = 0;

    __asm__ volatile("smc #0"
        : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3),
          "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
        :: "memory");
    if (out) {
        out[0] = x0; out[1] = x1; out[2] = x2; out[3] = x3;
    }
    return x0;
}

/* ---- Global driver state ---- */

static struct {
    int have_cfg;
    int started;
    volatile int state;
    int exp_mode;
    int assert_bit;
    int first_power_on;

    struct pearl_modem_config cfg;
    struct pmd_mem_plan plan;
    struct pmd_ring_desc q_norm[PMD_CCIF_Q_NUM];
    struct pmd_ring_desc q_exp[PMD_CCIF_Q_NUM];

    vm_offset_t topckgen;
    vm_offset_t infracfg;
    vm_offset_t gpio;
    vm_offset_t spm;
    vm_offset_t aoc;
    vm_offset_t ccif_ap;
    vm_offset_t ccif_md;
    vm_offset_t nc_va;

    uint16_t tx_seq[256];
    uint32_t rx_pkts;
    uint32_t tx_pkts;
    uint32_t rpc_cnt;
    uint32_t fs_cnt;
    uint32_t sys_cnt;
    uint32_t ee_bits;
    uint32_t ready_ms;
    char     ee_summary[160];

    /* md1drdi segment loaded from UFS md1img_a */
    unsigned char *drdi_buf;
    uint32_t drdi_len;
    uint32_t amms_set_total;
    int      amms_copy_done;

    /* Console-independent progress trace. printf() shares the kernel console
     * lock with the USB CDC streamer, so a stage that stalls cannot report
     * itself. This pair is plain memory and always readable from the shell. */
    volatile uint32_t stage;      /* monotonic stage id, 0 = never entered */
    volatile uint32_t stage_sub;  /* sub-step inside the current stage */
    volatile uint32_t stage_ms;   /* mach time (ms) when stage was entered */
    volatile int      owner_done; /* 1 = owner thread returned */
    volatile int      owner_err;  /* last negative return from the owner path */
    volatile uint32_t stop_at;    /* debug: stop before entering this stage id */
    volatile int      owner_running; /* 1 while the owner thread is alive */

    /* Read-only ext4 backing partitions for CCCI_FS: 0=protect1(X), 1=protect2(Y), 2=nvdata(Z) */
    struct lk_native_partition fs_part[3];
    struct lk_ext4             fs_ext4[3];
    int                        fs_part_ok[3];
    int                        fs_trace;
} g_md;

/* Single-owner, advisory diagnostics. The CDC reader never touches MMIO or
 * takes the owner's locks: even a stalled owner leaves its last phase visible.
 * Ring cursors can change while sampled; sample_ms is published last. */
struct md_ring_snapshot {
    uint32_t rx_rd, rx_wr, rx_len;
    uint32_t tx_rd, tx_wr, tx_len;
    uint32_t sample_ms;
};

static volatile struct {
    uint32_t loops, loop_ms, phase, queue;
    uint32_t last_rx_ms, last_rx_ch, last_rx_seq, last_rx_len;
    uint32_t busy, rch, sample_ms;
    struct md_ring_snapshot q5;
    uint32_t tx_ms, tx_q, tx_ch, tx_seq, tx_len;
    int tx_rc;
    uint32_t tx_ring_errors, doorbell_pending, doorbell_ch, doorbell_busy;
    uint32_t rx_errors, first_rx_error_ms, first_rx_error_q;
    int first_rx_error;
    struct md_ring_snapshot first_rx_ring;
    uint32_t at_timeouts, first_at_timeout_ms, first_at_busy, first_at_rch;
    struct md_ring_snapshot first_at_q5;
} g_md_diag;

static void md_snapshot_ring(unsigned qi, volatile struct md_ring_snapshot *out)
{
    const struct pmd_ring_desc *q = g_md.exp_mode ? &g_md.q_exp[qi] : &g_md.q_norm[qi];
    if (!g_md.nc_va || !q->rx_len || !q->tx_len ||
        g_md.plan.nc_size < 24U || q->ctl_off > g_md.plan.nc_size - 24U)
        return;
    out->rx_rd  = md_rd32(g_md.nc_va, q->ctl_off);
    out->rx_wr  = md_rd32(g_md.nc_va, q->ctl_off + 4U);
    out->rx_len = md_rd32(g_md.nc_va, q->ctl_off + 8U);
    out->tx_rd  = md_rd32(g_md.nc_va, q->ctl_off + 12U);
    out->tx_wr  = md_rd32(g_md.nc_va, q->ctl_off + 16U);
    out->tx_len = md_rd32(g_md.nc_va, q->ctl_off + 20U);
    out->sample_ms = md_now_ms();
}

static void md_snapshot_transport(uint32_t now)
{
    /* BUSY and RCHNUM are read-only observations here; only the existing owner
     * loop acknowledges RCHNUM. Never read these registers from the shell. */
    g_md_diag.busy = md_rd32(g_md.ccif_ap, CCIF_BUSY);
    g_md_diag.rch = md_rd32(g_md.ccif_ap, CCIF_RCHNUM);
    md_snapshot_ring(PMD_CCIF_Q_AT, &g_md_diag.q5);
    g_md_diag.sample_ms = now;
}

/* Stage markers for the owner path. Written with plain stores so they survive
 * a stall in any MMIO window; read back by `modem trace` over the CDC shell. */
/* MD_STAGE(X) executes the statement that FOLLOWS it. When MD_STAGELIM is set
 * to X, the owner aborts just before X runs, so a wedged stage never takes the
 * kernel down: the previous stage boundary stays observable over the shell. */
#define MD_STAGELIM  (g_md.stop_at)
#define MD_STAGE(id)  do { \
        if (MD_STAGELIM && (uint32_t)(id) >= MD_STAGELIM) { \
            g_md.stage = (uint32_t)(id); g_md.owner_done = 1; g_md.owner_err = -99; \
            g_md.owner_running = 0; return; } \
        g_md.stage_sub = 0; g_md.stage_ms = md_now_ms(); g_md.stage = (uint32_t)(id); \
    } while (0)
#define MD_STAGE_P(id) do { \
        if (MD_STAGELIM && (uint32_t)(id) >= MD_STAGELIM) { \
            g_md.stage = (uint32_t)(id); g_md.owner_done = 1; g_md.owner_err = -99; \
            g_md.owner_running = 0; return -9; } \
        g_md.stage_sub = 0; g_md.stage_ms = md_now_ms(); g_md.stage = (uint32_t)(id); \
    } while (0)
#define MD_SUB(id)   do { g_md.stage_sub = (uint32_t)(id); } while (0)

/* ---- AT mailbox (CCCI ch10 RX / ch12 TX, CCIF Q5) ---- */
#define MD_AT_SLOTS    8U
#define MD_AT_CMD_MAX  256U
#define MD_AT_RSP_MAX  2048U

struct md_at_slot {
    uint64_t token;
    uint32_t state; /* 0=free, 1=queued, 2=sent, 3=done */
    uint32_t timeout_ms;
    int      result;
    int      cancelled;
    char     cmd[MD_AT_CMD_MAX];
    char     rsp[MD_AT_RSP_MAX];
};

static LCK_GRP_DECLARE(g_at_grp, "pearl-md-at");
static LCK_MTX_DECLARE(g_at_lock, &g_at_grp);
static struct md_at_slot g_at_slots[MD_AT_SLOTS];
static uint64_t g_at_next_tok;
static int g_at_online;
static int g_at_active = -1;
static uint32_t g_at_sent_ms;
static char g_at_acc[MD_AT_RSP_MAX];
static uint32_t g_at_acc_len;
static int g_at_done_code; /* 0=pending, 1=OK, -1=ERROR */

/* ---- MIPC mailbox (CCCI ch216 RX / ch217 TX, CCIF Q5) ---- */
#define MD_MIPC_SLOTS      8U
#define MD_MIPC_FRAME_MAX  4096U
#define MD_MIPC_EV_MAX     16U

struct md_mipc_slot {
    uint64_t token;
    uint16_t txid;
    uint32_t state; /* 0=free, 1=queued, 2=sent, 3=done */
    uint32_t len;
    unsigned char buf[MD_MIPC_FRAME_MAX];
};

static LCK_GRP_DECLARE(g_mipc_grp, "pearl-md-mipc");
static LCK_MTX_DECLARE(g_mipc_lock, &g_mipc_grp);
static struct md_mipc_slot g_mipc_slots[MD_MIPC_SLOTS];
static uint64_t g_mipc_next_tok;
static uint16_t g_mipc_next_txid = 1U;
static int g_mipc_online;
static unsigned char g_mipc_ev_buf[MD_MIPC_EV_MAX][MD_MIPC_FRAME_MAX];
static uint32_t g_mipc_ev_len[MD_MIPC_EV_MAX];
static uint32_t g_mipc_ev_head, g_mipc_ev_tail;

/* ---- Ping diagnostic hook (for PEARL> modem ping) ---- */
static volatile int g_ping_wait;
static volatile uint32_t g_ping_got_len;
static volatile uint16_t g_ping_id;
static volatile uint16_t g_ping_seq;
static unsigned char g_ping_rx_head[64];

static void md_dpmaif_rx_hook(unsigned chan, const unsigned char *ip,
                              unsigned len, unsigned ver)
{
    if (g_ping_wait && ver == 4U && len >= 28U && ip[9] == 1U) {
        unsigned ihl = (unsigned)(ip[0] & 0x0FU) * 4U;
        if (ihl >= 20U && ihl + 8U <= len && ip[ihl] == 0U) { /* ICMP Echo Reply */
            uint16_t rid  = (uint16_t)(((unsigned)ip[ihl + 4U] << 8) | ip[ihl + 5U]);
            uint16_t rseq = (uint16_t)(((unsigned)ip[ihl + 6U] << 8) | ip[ihl + 7U]);
            if (rid == g_ping_id && rseq == g_ping_seq) {
                unsigned c = len < sizeof(g_ping_rx_head) ? len : (unsigned)sizeof(g_ping_rx_head);
                memcpy(g_ping_rx_head, ip, c);
                g_ping_got_len = len;
                g_ping_wait = 0;
            }
        }
    }
    (void)chan;
}

/* ---- Low-level CCIF TX ---- */

static int md_ccif_send_ch(unsigned ch)
{
    for (unsigned spins = 0; spins < 500U; ++spins) {
        if ((md_rd32(g_md.ccif_ap, CCIF_BUSY) & (1U << ch)) == 0U) {
            md_wr32(g_md.ccif_ap, CCIF_BUSY, 1U << ch);
            md_wr32(g_md.ccif_ap, CCIF_TCHNUM, ch);
            return 0;
        }
        delay_for_interval(10U, NSEC_PER_USEC);
    }
    /* Doorbell still pending; ring data is already committed in SMEM. */
    g_md_diag.doorbell_ch = ch;
    g_md_diag.doorbell_busy = md_rd32(g_md.ccif_ap, CCIF_BUSY);
    g_md_diag.doorbell_pending++;
    return 0;
}

static int md_ccif_tx(unsigned qi, unsigned ch, uint32_t d0, uint32_t d1,
                      uint32_t rsv, const unsigned char *pl, uint32_t len)
{
    struct pmd_ring_desc *q = g_md.exp_mode ? &g_md.q_exp[qi] : &g_md.q_norm[qi];
    struct pmd_ccci_hdr hdr;
    uint16_t seq = g_md.tx_seq[ch & 0xFFU]++ & 0x7FFFU;
    uint32_t ab = 1U;
    if (!g_md.assert_bit && (ch == PMD_CH_RPC_TX || ch == PMD_CH_FS_TX))
        ab = 0U;

    hdr.data0    = d0;
    hdr.data1    = d1;
    hdr.ch_seq   = (ch & 0xFFFFU) | ((uint32_t)seq << 16) | (ab << 31);
    hdr.reserved = rsv;
    g_md_diag.tx_ms = md_now_ms();
    g_md_diag.tx_q = qi;
    g_md_diag.tx_ch = ch;
    g_md_diag.tx_seq = seq;
    g_md_diag.tx_len = 16U + len;
    g_md_diag.tx_rc = -99; /* owner has not finished this send */

    for (unsigned tries = 0; tries < 500U; ++tries) {
        int rc = pmd_ring_write((volatile unsigned char *)g_md.nc_va, q, &hdr, pl, len);
        if (rc == 0) {
            g_md.tx_pkts++;
            rc = md_ccif_send_ch(qi);
            g_md_diag.tx_rc = rc;
            return rc;
        }
        if (rc != -3) {
            g_md_diag.tx_ring_errors++;
            g_md_diag.tx_rc = rc;
            return rc;
        }
        md_sleep_ms(1U);
    }
    g_md_diag.tx_ring_errors++;
    g_md_diag.tx_rc = -3;
    return -3;
}

/* ---- UFS helpers: md1drdi, nvram cache, RO ext4 partitions ---- */

static void md_load_drdi_from_ufs(void)
{
    if (g_md.drdi_buf) return;
    struct lk_native_partition part;
    if (yukino_storage_partition_open("md1img_a", &part)) {
        printf("YukinoXNU: MODEM md1img_a partition unavailable\n");
        return;
    }

    /* Fast path: walk MTK 0x58881688 image header chain from offset 0. */
    unsigned char hdr[0x200];
    uint64_t off = 0;
    uint64_t found_data = 0;
    uint32_t found_len = 0;
    for (unsigned i = 0; i < 32U && off + sizeof(hdr) <= part.bytes; ++i) {
        if (yukino_storage_partition_read(&part, off, sizeof(hdr), hdr))
            break;
        if (pmd_rd32(hdr) != PMD_MTK_SEG_MAGIC)
            break;
        uint32_t dsize = pmd_rd32(hdr + 4U);
        uint32_t hsz   = pmd_rd32(hdr + 0x28U);
        if (hsz < 0x40U || hsz > 0x1000U) hsz = 0x200U;
        if (!strncmp((const char *)(hdr + 8U), "md1drdi", 8)) {
            found_data = off + hsz;
            found_len  = dsize;
            break;
        }
        off = (off + (uint64_t)hsz + (uint64_t)dsize + 15ULL) & ~15ULL;
    }

    if (!found_len || found_len > 32U * 1024U * 1024U ||
        found_data + found_len > part.bytes) {
        printf("YukinoXNU: MODEM md1drdi segment not found in md1img_a\n");
        return;
    }

    unsigned char *buf = (unsigned char *)kalloc_data(found_len, Z_WAITOK);
    if (!buf) {
        printf("YukinoXNU: MODEM md1drdi alloc %u failed\n", found_len);
        return;
    }
    uint32_t pos = 0;
    while (pos < found_len) {
        unsigned chunk = (found_len - pos > 65536U) ? 65536U : (found_len - pos);
        if (yukino_storage_partition_read(&part, found_data + pos, chunk, buf + pos)) {
            kfree_data(buf, found_len);
            printf("YukinoXNU: MODEM md1drdi read error at +%u\n", pos);
            return;
        }
        pos += chunk;
    }
    g_md.drdi_buf = buf;
    g_md.drdi_len = found_len;
    printf("YukinoXNU: MODEM md1drdi loaded off=0x%llx len=0x%x\n",
           (unsigned long long)found_data, found_len);
}

static void md_fill_nvram_cache(void)
{
    struct pmd_smem_region *r = &g_md.plan.reg[PMD_SMEM_MD_NVRAM_CACHE];
    if (!r->present || !r->size || !r->ap_phy) {
        printf("YukinoXNU: MODEM no NVRAM cache SMEM region\n");
        return;
    }
    struct lk_native_partition part;
    if (yukino_storage_partition_open("nvram", &part)) {
        printf("YukinoXNU: MODEM nvram partition unavailable\n");
        return;
    }
    uint32_t copy_len = r->size;
    if ((uint64_t)copy_len > part.bytes) copy_len = (uint32_t)part.bytes;
    if (copy_len > 2U * 1024U * 1024U) copy_len = 2U * 1024U * 1024U;

    if (!copy_len) return;
    vm_offset_t dst = ml_io_map_unmappable((vm_offset_t)r->ap_phy, copy_len, VM_WIMG_WCOMB);
    if (!dst) {
        printf("YukinoXNU: MODEM NVRAM cache map failed pa=%llx sz=%x\n",
               (unsigned long long)r->ap_phy, copy_len);
        return;
    }
    static unsigned char chunk_buf[32768];
    uint32_t done = 0;
    while (done < copy_len) {
        unsigned n = (copy_len - done > sizeof(chunk_buf)) ?
                     (unsigned)sizeof(chunk_buf) : (copy_len - done);
        if (yukino_storage_partition_read(&part, done, n, chunk_buf))
            break;
        volatile unsigned char *vp = (volatile unsigned char *)(dst + done);
        for (unsigned i = 0; i < n; ++i) vp[i] = chunk_buf[i];
        done += n;
    }
    __asm__ volatile("dsb sy" ::: "memory");
    md_unmap_shared_ram(dst, copy_len);
    printf("YukinoXNU: MODEM NVRAM cache filled pa=%llx len=0x%x/0x%x\n",
           (unsigned long long)r->ap_phy, done, r->size);
}

static void md_open_fs_partitions(void)
{
    static const char *const names[3] = { "protect1", "protect2", "nvdata" };
    for (unsigned i = 0; i < 3U; ++i) {
        if (g_md.fs_part_ok[i]) continue;
        if (yukino_storage_partition_open(names[i], &g_md.fs_part[i])) {
            printf("YukinoXNU: MODEM FS part %s unavailable\n", names[i]);
            continue;
        }
        struct lk_ext4_io io = {
            &g_md.fs_part[i], g_md.fs_part[i].bytes, yukino_storage_partition_read
        };
        int e = lk_ext4_open(&g_md.fs_ext4[i], &io);
        if (!e) {
            g_md.fs_part_ok[i] = 1;
            printf("YukinoXNU: MODEM FS ext4 %s ready (%llu KiB)\n",
                   names[i], (unsigned long long)(g_md.fs_part[i].bytes >> 10));
        } else {
            printf("YukinoXNU: MODEM FS ext4 %s open failed %d\n", names[i], e);
            if (g_md.fs_trace) {
                unsigned char sb[104];
                int rc = yukino_storage_partition_read(&g_md.fs_part[i], 1024U,
                                                        sizeof(sb), sb);
                if (!rc) {
                    unsigned magic = (unsigned)sb[56] | ((unsigned)sb[57] << 8);
                    printf("YukinoXNU: MODEM FS %s superblock magic=%04x f2fs=%d "
                           "block_log=%u cluster_log=%u creator=%u rev=%u incompat=%08x ro=%08x\n",
                           names[i], magic, pmd_rd32(sb) == 0xf2f52010U,
                           pmd_rd32(sb + 24U), pmd_rd32(sb + 28U), pmd_rd32(sb + 72U),
                           pmd_rd32(sb + 76U), pmd_rd32(sb + 96U), pmd_rd32(sb + 100U));
                } else {
                    printf("YukinoXNU: MODEM FS %s superblock read failed %d\n", names[i], rc);
                }
            }
        }
    }
}

/* ---- CCCI_FS server (ch14 RX -> ch15 TX, Q4): RAM overlay over RO ext4 ---- */

#define MD_FS_MAX_FILES    512U
#define MD_FS_MAX_HANDLES  64U
#define MD_FS_FILE_CAP     LK_EXT4_FILE_SIZED_MAX
#define MD_FS_TRANSFER_CAP (256U * 1024U)
#define MD_FS_FIND_MAX     64U

struct md_fs_file {
    int  used;
    int  deleted;
    char key[128]; /* normalized "X:/md/..." */
    unsigned char *data;
    uint32_t size;
    uint32_t cap;
};

struct md_fs_handle {
    int      used;
    int      file_idx;
    uint32_t pos;
    uint32_t flags;
};

static struct md_fs_file   g_fs_files[MD_FS_MAX_FILES];
static struct md_fs_handle g_fs_handles[MD_FS_MAX_HANDLES];
static char     g_fs_find_names[MD_FS_FIND_MAX][64];
static uint32_t g_fs_find_cnt, g_fs_find_idx;

static struct {
    char path[160];
    uint32_t rsv, steps, offset, source, expected, received;
    unsigned char data[MD_FS_TRANSFER_CAP];
} g_fs_write;

static char g_fs_chain_path[160];
static uint32_t g_fs_chain_end, g_fs_chain_source_end;

static struct {
    uint32_t len, rsv;
    unsigned char packet[MD_FS_TRANSFER_CAP + 128U];
} g_fs_regular_write;

static int md_fs_norm_key(const char *mpath, int *drv_out, char *rel_out, unsigned rel_cap,
                          char *key_out, unsigned key_cap)
{
    int drv = pmd_fs_map_drive(mpath, rel_out, rel_cap);
    if (drv < 0) return -1;
    static const char letters[4] = { 'X', 'Y', 'Z', 'S' };
    snprintf(key_out, key_cap, "%c:%s", letters[drv], rel_out);
    if (drv_out) *drv_out = drv;
    return 0;
}

static int md_fs_find_file(const char *key)
{
    int deleted = -1;
    for (unsigned i = 0; i < MD_FS_MAX_FILES; ++i) {
        if (!g_fs_files[i].used || strcmp(g_fs_files[i].key, key)) continue;
        if (!g_fs_files[i].deleted) return (int)i;
        deleted = (int)i;
    }
    return deleted;
}

static int md_fs_ensure_file(const char *mpath, int create)
{
    int drv = -1;
    char rel[120], key[128];
    if (md_fs_norm_key(mpath, &drv, rel, sizeof(rel), key, sizeof(key)))
        return -1;

    int idx = md_fs_find_file(key);
    if (idx >= 0) {
        if (g_fs_files[idx].deleted) {
            if (!create) return -1;
            g_fs_files[idx].deleted = 0;
            g_fs_files[idx].size = 0;
        }
        return idx;
    }

    /* Check RO ext4 backing partition first (X=0, Y=1, Z=2). */
    unsigned ext4_sz = 0, is_dir = 0;
    int in_ext4 = 0;
    if (drv >= 0 && drv < 3 && g_md.fs_part_ok[drv]) {
        if (!lk_ext4_stat(&g_md.fs_ext4[drv], rel, &is_dir, &ext4_sz) && !is_dir)
            in_ext4 = 1;
    }
    if (!in_ext4 && !create) return -1;
    if (ext4_sz > MD_FS_FILE_CAP) {
        if (g_md.fs_trace)
            printf("YukinoXNU: MODEM FS file exceeds capacity '%s' size=%u\n", key, ext4_sz);
        return -1;
    }

    int slot = -1;
    for (unsigned i = 0; i < MD_FS_MAX_FILES; ++i) {
        if (!g_fs_files[i].used) { slot = (int)i; break; }
    }
    if (slot < 0) {
        if (g_md.fs_trace)
            printf("YukinoXNU: MODEM FS file table full '%s'\n", key);
        return -1;
    }

    struct md_fs_file *f = &g_fs_files[slot];
    bzero(f, sizeof(*f));
    strlcpy(f->key, key, sizeof(f->key));
    f->used = 1;

    if (in_ext4 && ext4_sz > 0) {
        f->data = kalloc_data(ext4_sz, Z_WAITOK);
        if (!f->data) { f->used = 0; return -1; }
        unsigned got = 0;
        int rc = lk_ext4_file_sized(&g_md.fs_ext4[drv], rel, f->data, ext4_sz, &got);
        if (rc || got != ext4_sz) {
            if (g_md.fs_trace)
                printf("YukinoXNU: MODEM FS backing read %s rc=%d got=%u expected=%u\n",
                       key, rc, got, ext4_sz);
            kfree_data(f->data, ext4_sz);
            f->used = 0;
            return -1;
        }
        f->cap = f->size = got;
    }
    return slot;
}

static int md_fs_grow_file(struct md_fs_file *f, uint32_t need)
{
    if (need > MD_FS_FILE_CAP) return -1;
    if (need <= f->cap) return 0;
    uint32_t ncap = f->cap ? f->cap * 2U : 4096U;
    while (ncap < need) ncap *= 2U;
    if (ncap > MD_FS_FILE_CAP) ncap = MD_FS_FILE_CAP;
    unsigned char *nb = (unsigned char *)kalloc_data(ncap, Z_WAITOK);
    if (!nb) return -1;
    if (f->data && f->size) memcpy(nb, f->data, f->size);
    if (f->data) kfree_data(f->data, f->cap);
    f->data = nb;
    f->cap  = ncap;
    return 0;
}

static void md_fs_send_reply(uint32_t rsv, uint32_t op, uint32_t nblk,
                             const unsigned char *body, uint32_t body_len)
{
    static unsigned char pkt[PMD_FS_PKT_MAX - 16U];
    uint32_t off = 0;
    do {
        uint32_t data0;
        uint32_t sent = off;
        uint32_t len = pmd_fs_reply_fragment(op, nblk, body, body_len, &off, &data0, pkt);
        int rc = md_ccif_tx(PMD_CCIF_Q_FS, PMD_CH_FS_TX, data0, 16U + len, rsv, pkt, len);
        if (rc) {
            printf("YukinoXNU: MODEM FS reply op=%04x sent=%u/%u rc=%d\n",
                   op, sent, body_len, rc);
            break;
        }
    } while (off < body_len);
}

static void md_fs_reply_u32(uint32_t rsv, uint32_t op, uint32_t val)
{
    unsigned char b[16];
    lk_u32 pos = 0;
    pmd_lv_append(b, sizeof(b), &pos, &val, 4U);
    md_fs_send_reply(rsv, op, 1U, b, pos);
}

static void md_fs_commit_write(uint32_t rsv, uint32_t steps, const char *path,
                               uint32_t offset, uint32_t source, const unsigned char *data,
                               uint32_t size, int fragmented)
{
    uint32_t status = 1U;
    if (offset <= MD_FS_FILE_CAP && size <= MD_FS_FILE_CAP - offset) {
        int idx = md_fs_ensure_file(path, 1);
        if (idx >= 0 && !md_fs_grow_file(&g_fs_files[idx], offset + size)) {
            struct md_fs_file *f = &g_fs_files[idx];
            if (offset > f->size) bzero(f->data + f->size, offset - f->size);
            if (size) memcpy(f->data + offset, data, size);
            if (offset + size > f->size) f->size = offset + size;
            status = 0U;
        }
    }
    if (!status && (fragmented || g_fs_chain_end)) {
        strlcpy(g_fs_chain_path, path, sizeof(g_fs_chain_path));
        g_fs_chain_end = offset + size;
        g_fs_chain_source_end = source && source <= UINT32_MAX - size ? source + size : 0U;
    }
    if (g_md.fs_trace)
        printf("YukinoXNU: MODEM FS compact write '%s' off=%u len=%u status=%u fragmented=%d\n",
               path, offset, size, status, fragmented);
    unsigned char reply[32];
    uint32_t used;
    if (!pmd_fs_compact_reply(reply, sizeof(reply), &used, PMD_FS_CMPT_WRITE,
                              steps, status, 0U, NULL, status ? 0U : size))
        md_fs_send_reply(rsv, PMD_FS_CMPT_WRITE, 3U, reply, used);
}

static void md_fs_handle_compact_write(const unsigned char *pkt, uint32_t len, uint32_t rsv)
{
    int more = !!(pmd_rd32(pkt) & PMD_FS_MORE);
    const unsigned char *body = pkt + 20U;
    uint32_t body_len = len - 20U;
    struct pmd_fs_write_head head;
    char path[160], key[128], rel[120];
    if (!pmd_fs_parse_write_head(body, body_len, more, &head) &&
        pmd_fs_decode_path(head.path.data, head.path.len, path, sizeof(path)) > 0 &&
        !md_fs_norm_key(path, NULL, rel, sizeof(rel), key, sizeof(key))) {
        g_fs_write.expected = 0;
        /* A record can span several transfers. The modem signals continuation
         * with a nonzero descriptor state or the next source buffer address. */
        if (!head.offset && g_fs_chain_end && !strcmp(path, g_fs_chain_path) &&
            (head.state || (head.source && head.source == g_fs_chain_source_end)))
            head.offset = g_fs_chain_end;
        else
            g_fs_chain_end = 0;
        if (!more) {
            md_fs_commit_write(rsv, head.steps, path, head.offset, head.source, head.data.data,
                               head.data.len, 0);
            return;
        }
        if (!head.total || head.total > MD_FS_TRANSFER_CAP || head.offset > MD_FS_FILE_CAP ||
            head.total > MD_FS_FILE_CAP - head.offset ||
            head.data.len >= head.total) {
            if (g_md.fs_trace)
                printf("YukinoXNU: MODEM FS invalid write head '%s' off=%u total=%u first=%u\n",
                       path, head.offset, head.total, head.data.len);
            return;
        }
        strlcpy(g_fs_write.path, path, sizeof(g_fs_write.path));
        g_fs_write.rsv = rsv;
        g_fs_write.steps = head.steps;
        g_fs_write.offset = head.offset;
        g_fs_write.source = head.source;
        g_fs_write.expected = head.total;
        g_fs_write.received = head.data.len;
        memcpy(g_fs_write.data, head.data.data, head.data.len);
        if (g_md.fs_trace)
            printf("YukinoXNU: MODEM FS write head '%s' off=%u total=%u first=%u state=%x source=%x rsv=%u\n",
                   path, head.offset, head.total, head.data.len, head.state, head.source, rsv);
        return;
    }
    if (!g_fs_write.expected || rsv != g_fs_write.rsv) {
        if (g_md.fs_trace)
            printf("YukinoXNU: MODEM FS write without matching head more=%d len=%u rsv=%u\n",
                   more, body_len, rsv);
        return;
    }

    uint32_t remaining = g_fs_write.expected - g_fs_write.received;
    if (body_len > remaining && !more && body_len - remaining <= 3U) {
        uint32_t end = remaining;
        while (end < body_len && !body[end]) ++end;
        if (end == body_len) body_len = remaining;
    }
    if (!body_len || (more ? body_len >= remaining : body_len != remaining)) {
        if (g_md.fs_trace)
            printf("YukinoXNU: MODEM FS invalid write continuation more=%d len=%u remaining=%u\n",
                   more, body_len, remaining);
        g_fs_write.expected = 0;
        return;
    }
    memcpy(g_fs_write.data + g_fs_write.received, body, body_len);
    g_fs_write.received += body_len;
    if (!more) {
        md_fs_commit_write(rsv, g_fs_write.steps, g_fs_write.path, g_fs_write.offset, g_fs_write.source,
                           g_fs_write.data, g_fs_write.received, 1);
        g_fs_write.expected = 0;
    }
}

/* A regular WRITE has one LV stream. Its first packet includes the block
 * count and the continuations repeat only the CCCI header and operation. */
static int md_fs_collect_write(const unsigned char **pkt, uint32_t *len, uint32_t rsv)
{
    int more = !!(pmd_rd32(*pkt) & PMD_FS_MORE);
    uint32_t blocks = *len >= 32U ? pmd_rd32(*pkt + 20U) : 0;
    int head = (blocks == 2U || blocks == 3U) && pmd_rd32(*pkt + 24U) == 4U;
    if (head && more) {
        memcpy(g_fs_regular_write.packet, *pkt, *len);
        g_fs_regular_write.rsv = rsv;
        g_fs_regular_write.len = *len;
        return 0;
    }
    if (!g_fs_regular_write.len || g_fs_regular_write.rsv != rsv)
        return !more;
    if (head && !more) {
        struct pmd_lv lv[PMD_LV_MAX];
        if (!pmd_lv_parse(*pkt + 20U, *len - 20U, &blocks, lv)) {
            g_fs_regular_write.len = 0;
            return 1;
        }
    }

    uint32_t payload = *len - 20U;
    if (payload > sizeof(g_fs_regular_write.packet) - g_fs_regular_write.len) {
        g_fs_regular_write.len = 0;
        md_fs_reply_u32(rsv, 0x1004U, 1U);
        return 0;
    }
    memcpy(g_fs_regular_write.packet + g_fs_regular_write.len, *pkt + 20U, payload);
    g_fs_regular_write.len += payload;
    if (more) return 0;
    *pkt = g_fs_regular_write.packet;
    *len = g_fs_regular_write.len;
    g_fs_regular_write.len = 0;
    return 1;
}

static void md_handle_fs(const unsigned char *pkt, uint32_t len)
{
    if (len < 20U || len > PMD_FS_PKT_MAX) return;
    uint32_t rsv = pmd_rd32(pkt + 12U);
    uint32_t op  = pmd_rd32(pkt + 16U) & 0x7FFFFFFFU;
    g_md.fs_cnt++;
    if (op == PMD_FS_CMPT_WRITE) {
        md_fs_handle_compact_write(pkt, len, rsv);
        return;
    }
    if (op == 0x1004U && !md_fs_collect_write(&pkt, &len, rsv)) return;
    if (len < 24U) return;

    lk_u32 nblk = 0;
    struct pmd_lv lv[PMD_LV_MAX];
    if (pmd_lv_parse(pkt + 20U, len - 20U, &nblk, lv)) {
        if (g_md.fs_trace)
            printf("YukinoXNU: MODEM FS invalid request op=%04x data0=%08x len=%u\n",
                   op, pmd_rd32(pkt), len);
        md_fs_reply_u32(rsv, op, (uint32_t)-2);
        return;
    }

    static unsigned char rep[MD_FS_TRANSFER_CAP + 128U];
    lk_u32 rpos = 0;
    char mpath[160];

    switch (op) {
    case 0x1001U: { /* FS_OP_OPEN: {utf16 path}{u32 flag} -> {s32 handle} */
        if (nblk < 2U || lv[1].len < 4U) { md_fs_reply_u32(rsv, op, (uint32_t)-2); break; }
        pmd_fs_decode_path(lv[0].data, lv[0].len, mpath, sizeof(mpath));
        uint32_t fl = pmd_rd32(lv[1].data);
        /* FS_CREATE = 0x10000, FS_CREATE_ALWAYS = 0x20000, FS_READ_WRITE = 0 */
        int create = ((fl & 0x30000U) != 0U);
        int fidx = md_fs_ensure_file(mpath, create);
        if (g_md.fs_trace)
            printf("YukinoXNU: MODEM FS open '%s' flags=%x found=%d\n", mpath, fl, fidx >= 0);
        if (fidx < 0) {
            md_fs_reply_u32(rsv, op, (uint32_t)-9); /* FS_FILE_NOT_FOUND */
            break;
        }
        if (fl & 0x20000U) g_fs_files[fidx].size = 0; /* CREATE_ALWAYS truncates */
        int h = -1;
        for (unsigned i = 1U; i < MD_FS_MAX_HANDLES; ++i) {
            if (!g_fs_handles[i].used) { h = (int)i; break; }
        }
        if (h < 0) { md_fs_reply_u32(rsv, op, (uint32_t)-5); break; }
        g_fs_handles[h] = (struct md_fs_handle){ 1, fidx, 0, fl };
        md_fs_reply_u32(rsv, op, (uint32_t)h);
        break;
    }
    case 0x1002U: { /* FS_OP_SEEK: {h}{off}{whence} -> {s32 newpos} */
        if (nblk < 3U) { md_fs_reply_u32(rsv, op, (uint32_t)-2); break; }
        uint32_t h = pmd_rd32(lv[0].data);
        int32_t  off = (int32_t)pmd_rd32(lv[1].data);
        uint32_t wh  = pmd_rd32(lv[2].data);
        if (h >= MD_FS_MAX_HANDLES || !g_fs_handles[h].used) { md_fs_reply_u32(rsv, op, (uint32_t)-9); break; }
        struct md_fs_file *f = &g_fs_files[g_fs_handles[h].file_idx];
        int64_t np = (wh == 0U) ? off : (wh == 1U) ? ((int64_t)g_fs_handles[h].pos + off) : ((int64_t)f->size + off);
        if (np < 0) np = 0;
        if ((uint64_t)np > MD_FS_FILE_CAP) np = MD_FS_FILE_CAP;
        g_fs_handles[h].pos = (uint32_t)np;
        md_fs_reply_u32(rsv, op, (uint32_t)np);
        break;
    }
    case 0x1003U: { /* FS_OP_READ: {h}{want} -> 3 blocks {status}{got}{data} */
        if (nblk < 2U) { md_fs_reply_u32(rsv, op, (uint32_t)-2); break; }
        uint32_t h    = pmd_rd32(lv[0].data);
        uint32_t want = pmd_rd32(lv[1].data);
        if (h >= MD_FS_MAX_HANDLES || !g_fs_handles[h].used) { md_fs_reply_u32(rsv, op, (uint32_t)-9); break; }
        struct md_fs_file *f = &g_fs_files[g_fs_handles[h].file_idx];
        uint32_t pos = g_fs_handles[h].pos;
        uint32_t avail = (pos < f->size) ? (f->size - pos) : 0U;
        uint32_t got = (want < avail) ? want : avail;
        if (got > MD_FS_TRANSFER_CAP) got = MD_FS_TRANSFER_CAP;
        uint32_t st = 0U;
        pmd_lv_append(rep, sizeof(rep), &rpos, &st, 4U);
        pmd_lv_append(rep, sizeof(rep), &rpos, &got, 4U);
        pmd_lv_append(rep, sizeof(rep), &rpos, (got && f->data) ? (f->data + pos) : NULL, got);
        g_fs_handles[h].pos = pos + got;
        md_fs_send_reply(rsv, op, 3U, rep, rpos);
        break;
    }
    case 0x1004U: { /* FS_OP_WRITE: {h}{data}{len} -> {s32 status} */
        if (nblk < 2U || lv[0].len < 4U) { md_fs_reply_u32(rsv, op, (uint32_t)-2); break; }
        uint32_t h = pmd_rd32(lv[0].data);
        if (h >= MD_FS_MAX_HANDLES || !g_fs_handles[h].used) { md_fs_reply_u32(rsv, op, (uint32_t)-9); break; }
        struct md_fs_file *f = &g_fs_files[g_fs_handles[h].file_idx];
        uint32_t wlen = lv[1].len;
        uint32_t end = g_fs_handles[h].pos + wlen;
        if (md_fs_grow_file(f, end)) { md_fs_reply_u32(rsv, op, (uint32_t)-5); break; }
        if (g_fs_handles[h].pos > f->size) bzero(f->data + f->size, g_fs_handles[h].pos - f->size);
        if (wlen) memcpy(f->data + g_fs_handles[h].pos, lv[1].data, wlen);
        g_fs_handles[h].pos = end;
        if (end > f->size) f->size = end;
        if (g_md.fs_trace && len > PMD_FS_PKT_MAX)
            printf("YukinoXNU: MODEM FS regular write '%s' len=%u status=0 fragmented=1\n",
                   f->key, wlen);
        md_fs_reply_u32(rsv, op, 0U);
        break;
    }
    case 0x1005U: { /* FS_OP_CLOSE */
        if (nblk >= 1U) {
            uint32_t h = pmd_rd32(lv[0].data);
            if (h < MD_FS_MAX_HANDLES) g_fs_handles[h].used = 0;
        }
        md_fs_reply_u32(rsv, op, 0U);
        break;
    }
    case 0x1006U: { /* FS_OP_CLOSE_ALL */
        bzero(g_fs_handles, sizeof(g_fs_handles));
        md_fs_reply_u32(rsv, op, 0U);
        break;
    }
    case 0x1007U: /* FS_OP_CREATE_DIR */
    case 0x1008U: /* FS_OP_REMOVE_DIR */
    case 0x1011U: /* FS_OP_OPEN_HINT */
    case 0x1014U: /* FS_OP_FIND_CLOSE */
    case 0x1017U: /* FS_OP_LOCK/SHUTDOWN */
    case 0x1021U: /* FS_OP_RESTORE */
        md_fs_reply_u32(rsv, op, 0U);
        break;
    case 0x1016U: /* FS_OP_UNLOCK_ALL: firmware contract = 1 block {1} */
    case 0x101AU: /* FS_OP_GET_DRIVE:  firmware contract = 1 block {1} */
    case 0x101CU: /* FS_OP_SET_DISK_FLAG: firmware contract = 1 block {1} */
        md_fs_reply_u32(rsv, op, 1U);
        break;
    case 0x1009U: { /* FS_OP_GET_FILE_SIZE: {h} -> {status}{size} */
        if (nblk < 1U) { md_fs_reply_u32(rsv, op, (uint32_t)-2); break; }
        uint32_t h = pmd_rd32(lv[0].data);
        if (h >= MD_FS_MAX_HANDLES || !g_fs_handles[h].used) { md_fs_reply_u32(rsv, op, (uint32_t)-9); break; }
        uint32_t st = 0U, sz = g_fs_files[g_fs_handles[h].file_idx].size;
        pmd_lv_append(rep, sizeof(rep), &rpos, &st, 4U);
        pmd_lv_append(rep, sizeof(rep), &rpos, &sz, 4U);
        md_fs_send_reply(rsv, op, 2U, rep, rpos);
        break;
    }
    case 0x100BU: /* FS_OP_RENAME */
    case 0x100CU: { /* FS_OP_MOVE: {src}{dst} */
        if (nblk >= 2U) {
            char src[160], dst[160], rel[120], skey[128], dkey[128];
            pmd_fs_decode_path(lv[0].data, lv[0].len, src, sizeof(src));
            pmd_fs_decode_path(lv[1].data, lv[1].len, dst, sizeof(dst));
            int sidx = md_fs_ensure_file(src, 0);
            if (sidx >= 0 && !md_fs_norm_key(dst, NULL, rel, sizeof(rel), dkey, sizeof(dkey))) {
                int didx = md_fs_find_file(dkey);
                if (didx >= 0 && didx != sidx) g_fs_files[didx].deleted = 1;
                strlcpy(g_fs_files[sidx].key, dkey, sizeof(g_fs_files[sidx].key));
                if (g_md.fs_trace)
                    printf("YukinoXNU: MODEM FS move '%s' -> '%s'\n", src, dst);
                (void)skey;
                md_fs_reply_u32(rsv, op, 0U);
                break;
            }
        }
        md_fs_reply_u32(rsv, op, (uint32_t)-9);
        break;
    }
    case 0x100FU: { /* FS_OP_DELETE */
        if (nblk >= 1U) {
            pmd_fs_decode_path(lv[0].data, lv[0].len, mpath, sizeof(mpath));
            int fidx = md_fs_ensure_file(mpath, 0);
            if (fidx >= 0) {
                g_fs_files[fidx].deleted = 1;
                if (g_md.fs_trace)
                    printf("YukinoXNU: MODEM FS delete '%s'\n", mpath);
                md_fs_reply_u32(rsv, op, 0U);
                break;
            }
        }
        md_fs_reply_u32(rsv, op, (uint32_t)-9);
        break;
    }
    case 0x1010U: { /* FS_OP_GET_ATTRIBUTES: {path} -> 1 block {attr or -2(ENOENT)} */
        uint32_t ret = (uint32_t)-2;
        if (nblk >= 1U) {
            pmd_fs_decode_path(lv[0].data, lv[0].len, mpath, sizeof(mpath));
            int drv = -1;
            char rel[120], key[128];
            if (!md_fs_norm_key(mpath, &drv, rel, sizeof(rel), key, sizeof(key))) {
                int fidx = md_fs_find_file(key);
                if (fidx >= 0 && !g_fs_files[fidx].deleted) {
                    ret = 0x20U; /* ATTR_ARCHIVE */
                } else if (fidx < 0 && drv >= 0 && drv < 3 && g_md.fs_part_ok[drv]) {
                    unsigned is_dir = 0, sz = 0;
                    if (!lk_ext4_stat(&g_md.fs_ext4[drv], rel, &is_dir, &sz))
                        ret = is_dir ? 0x10U : 0x20U;
                }
            }
        }
        md_fs_reply_u32(rsv, op, ret);
        break;
    }
    case 0x1012U: /* FS_OP_FIND_FIRST */
    case 0x1013U: { /* FS_OP_FIND_NEXT: 3 blocks {handle}{4B entry}{utf16 name} */
        if (op == 0x1012U) {
            g_fs_find_cnt = 0;
            g_fs_find_idx = 0;
            if (nblk >= 1U) {
                pmd_fs_decode_path(lv[0].data, lv[0].len, mpath, sizeof(mpath));
                /* Strip trailing wildcard ("\\*" or "\\*.*"). */
                char *star = strrchr(mpath, '*');
                if (star) {
                    while (star > mpath && star[-1] != '\\' && star[-1] != '/') --star;
                    *star = 0;
                }
                int drv = -1;
                char rel[120], key[128];
                if (!md_fs_norm_key(mpath, &drv, rel, sizeof(rel), key, sizeof(key)) &&
                    drv >= 0 && drv < 3 && g_md.fs_part_ok[drv]) {
                    unsigned cnt = 0;
                    if (!lk_ext4_list_dir(&g_md.fs_ext4[drv], rel, g_fs_find_names, MD_FS_FIND_MAX, &cnt))
                        g_fs_find_cnt = cnt;
                }
            }
        }
        if (g_fs_find_idx < g_fs_find_cnt) {
            const char *nm = g_fs_find_names[g_fs_find_idx++];
            uint32_t fh = 1U;
            uint32_t ent = 0U;
            unsigned char u16[130];
            uint32_t ulen = 0;
            while (*nm && ulen + 2U < sizeof(u16)) {
                u16[ulen++] = (unsigned char)*nm++;
                u16[ulen++] = 0;
            }
            u16[ulen++] = 0; u16[ulen++] = 0;
            pmd_lv_append(rep, sizeof(rep), &rpos, &fh, 4U);
            pmd_lv_append(rep, sizeof(rep), &rpos, &ent, 4U);
            pmd_lv_append(rep, sizeof(rep), &rpos, u16, ulen);
            md_fs_send_reply(rsv, op, 3U, rep, rpos);
        } else {
            md_fs_reply_u32(rsv, op, (uint32_t)-18); /* FS_NO_MORE_FILES */
        }
        break;
    }
    case PMD_FS_CMPT_READ: {
        uint32_t address, roff, want;
        if (nblk < 2U || pmd_fs_compact_read(&lv[1], &address, &roff, &want)) {
            md_fs_reply_u32(rsv, op, (uint32_t)-2);
            break;
        }
        pmd_fs_decode_path(lv[0].data, lv[0].len, mpath, sizeof(mpath));
        int fidx = md_fs_ensure_file(mpath, 0);
        const unsigned char *data = NULL;
        uint32_t got = 0;
        if (fidx >= 0) {
            struct md_fs_file *f = &g_fs_files[fidx];
            uint32_t avail = roff < f->size ? f->size - roff : 0U;
            got = want < avail ? want : avail;
            if (got > MD_FS_TRANSFER_CAP) got = MD_FS_TRANSFER_CAP;
            if (got) data = f->data + roff;
        }
        if (g_md.fs_trace)
            printf("YukinoXNU: MODEM FS compact read '%s' off=%u want=%u got=%u found=%d\n",
                   mpath, roff, want, got, fidx >= 0);
        /* The measured missing-file reply also has four blocks, with zero bytes. */
        if (!pmd_fs_compact_reply(rep, sizeof(rep), &rpos, op, pmd_rd32(lv[1].data),
                                  0U, address, data, got))
            md_fs_send_reply(rsv, op, 4U, rep, rpos);
        break;
    }
    case 0x1025U: { /* FS_OP_GET_FILE_DETAIL -> {ENOENT=-2} */
        md_fs_reply_u32(rsv, op, (uint32_t)-2);
        break;
    }
    default:
        md_fs_reply_u32(rsv, op, 0U);
        break;
    }
}

/* ---- CCCI_RPC server (ch32 RX -> ch33 TX, Q1) ---- */

struct pearl_gpio_ent {
    const char *name;
    uint32_t pin;
};

static const struct pearl_gpio_ent k_pearl_gpios[] = {
    { "GPIO_SIM1_HOT_PLUG", 42U },
    { "GPIO_SIM2_HOT_PLUG", 43U },
    { "GPIO_SIM2_SCLK",     44U },
    { "GPIO_SIM2_SRST",     45U },
    { "GPIO_SIM2_SIO",      46U },
    { "GPIO_SIM1_SIO",      47U },
    { "GPIO_SIM1_SRST",     48U },
    { "GPIO_SIM1_SCLK",     49U },
};

static void md_rpc_send(uint32_t rsv, uint32_t op, uint32_t nblk,
                        const unsigned char *body, uint32_t body_len)
{
    unsigned char buf[512];
    if (8U + body_len > sizeof(buf)) return;
    pmd_wr32(buf + 0U, op | 0xFFFF0000U);
    pmd_wr32(buf + 4U, nblk);
    if (body_len) memcpy(buf + 8U, body, body_len);
    md_ccif_tx(PMD_CCIF_Q_RPC, PMD_CH_RPC_TX, 0U, 16U + 8U + body_len, rsv, buf, 8U + body_len);
}

static void md_handle_rpc(const unsigned char *pkt, uint32_t len)
{
    if (len < 24U) return;
    uint32_t rsv = pmd_rd32(pkt + 12U);
    uint32_t op  = pmd_rd32(pkt + 16U);
    g_md.rpc_cnt++;

    lk_u32 nblk = 0;
    struct pmd_lv lv[PMD_LV_MAX];
    if (pmd_lv_parse(pkt + 20U, len - 20U, &nblk, lv)) return;

    unsigned char rep[256];
    lk_u32 rpos = 0;

    switch (op) {
    case 0x4002U: { /* IPC_RPC_GET_GPIO_NUM_OP */
        int found = -5;
        if (nblk >= 1U && lv[0].len > 0U) {
            char name[64];
            unsigned n = lv[0].len < sizeof(name) - 1U ? lv[0].len : (unsigned)sizeof(name) - 1U;
            memcpy(name, lv[0].data, n);
            name[n] = 0;
            for (unsigned i = 0; i < sizeof(k_pearl_gpios) / sizeof(k_pearl_gpios[0]); ++i) {
                if (!strcmp(name, k_pearl_gpios[i].name)) {
                    found = (int)k_pearl_gpios[i].pin;
                    break;
                }
            }
        }
        uint32_t v = (uint32_t)found;
        pmd_lv_append(rep, sizeof(rep), &rpos, &v, 4U);
        md_rpc_send(rsv, op, 1U, rep, rpos);
        break;
    }
    case 0x4006U: { /* IPC_RPC_GET_GPIO_VAL_OP */
        uint32_t val = 0U;
        if (nblk >= 1U && lv[0].len >= 4U && g_md.gpio) {
            uint32_t pin = pmd_rd32(lv[0].data);
            if (pin < 256U) {
                uint32_t din = md_rd32(g_md.gpio, 0x200U + (pin / 32U) * 0x10U);
                val = (din >> (pin % 32U)) & 1U;
            }
        }
        pmd_lv_append(rep, sizeof(rep), &rpos, &val, 4U);
        md_rpc_send(rsv, op, 1U, rep, rpos);
        break;
    }
    case 0x4005U: { /* IPC_RPC_GET_EINT_ATTR_OP */
        uint32_t ret = (uint32_t)-11, outv = 0;
        if (nblk >= 3U && lv[2].len >= 4U) {
            char name[64];
            unsigned n = lv[0].len < sizeof(name) - 1U ? lv[0].len : (unsigned)sizeof(name) - 1U;
            memcpy(name, lv[0].data, n);
            name[n] = 0;
            uint32_t qtype = pmd_rd32(lv[2].data);
            int sim = -1;
            if (strnstr(name, "SIM1", sizeof(name))) sim = 0;
            else if (strnstr(name, "SIM2", sizeof(name))) sim = 1;
            if (sim >= 0) {
                ret = (uint32_t)pmd_sim_eint_attr((unsigned)sim, qtype, &outv);
                printf("YukinoXNU: MODEM EINT sim=%d query=%u value=%u rc=%d\n",
                       sim + 1, qtype, outv, (int32_t)ret);
            }
        }
        pmd_lv_append(rep, sizeof(rep), &rpos, &ret, 4U);
        if (ret == 0U) {
            pmd_lv_append(rep, sizeof(rep), &rpos, &outv, 4U);
            md_rpc_send(rsv, op, 2U, rep, rpos);
        } else {
            md_rpc_send(rsv, op, 1U, rep, rpos);
        }
        break;
    }
    case 0x400DU: { /* IPC_RPC_CCCI_LHIF_MAPPING */
        uint32_t z = 0U;
        pmd_lv_append(rep, sizeof(rep), &rpos, &z, 4U);
        pmd_lv_append(rep, sizeof(rep), &rpos, &z, 4U);
        md_rpc_send(rsv, op, 2U, rep, rpos);
        break;
    }
    case 0x400EU: { /* IPC_RPC_DTSI_QUERY_OP */
        unsigned char dtsi_out[68];
        memset(dtsi_out, 0x0F, sizeof(dtsi_out));
        if (nblk >= 1U && lv[0].len >= 66U) {
            char prop[65];
            memcpy(prop, lv[0].data + 2U, 64U);
            prop[64] = 0;
            if (!strcmp(prop, "mediatek,md_drdi_rf_set_idx")) {
                /* Pearl verified value: 2 (stock 5 asserts in mml1_rf_error_check). */
                pmd_wr32(dtsi_out, 2U);
            } else if (!strcmp(prop, "mediatek,md_product_name_model_id")) {
                pmd_wr32(dtsi_out, 0x0F0F0F0FU);
            }
        }
        uint32_t ok = 0U;
        pmd_lv_append(rep, sizeof(rep), &rpos, &ok, 4U);
        pmd_lv_append(rep, sizeof(rep), &rpos, dtsi_out, sizeof(dtsi_out));
        md_rpc_send(rsv, op, 2U, rep, rpos);
        break;
    }
    case 0x400FU: { /* IPC_RPC_QUERY_AP_SYS_PROPERTY: CRITICAL 2-block reply {5, "pearl\0"} */
        static const char prod[] = "pearl";
        uint32_t plen = 5U;
        pmd_lv_append(rep, sizeof(rep), &rpos, &plen, 4U);
        pmd_lv_append(rep, sizeof(rep), &rpos, prod, sizeof(prod));
        md_rpc_send(rsv, op, 2U, rep, rpos);
        break;
    }
    case 0x4010U: { /* IPC_RPC_SAR_TABLE_IDX_QUERY_OP: 2-block {0, 0} */
        uint32_t z = 0U;
        pmd_lv_append(rep, sizeof(rep), &rpos, &z, 4U);
        pmd_lv_append(rep, sizeof(rep), &rpos, &z, 4U);
        md_rpc_send(rsv, op, 2U, rep, rpos);
        break;
    }
    case 0x4012U: { /* IPC_RPC_TRNG: SMC 0xC200026A(0x74726e67) -> {0, rnd} */
        uint64_t smc_out[4] = {0};
        md_smc(MTK_SIP_GET_RND, MTK_TRNG_MAGIC, 0, 0, smc_out);
        uint32_t ok = 0U, rnd = (uint32_t)smc_out[0];
        if (!rnd) read_random(&rnd, sizeof(rnd));
        pmd_lv_append(rep, sizeof(rep), &rpos, &ok, 4U);
        pmd_lv_append(rep, sizeof(rep), &rpos, &rnd, 4U);
        md_rpc_send(rsv, op, 2U, rep, rpos);
        break;
    }
    case 0x4014U: { /* IPC_RPC_AMMS_DRDI_CONTROL */
        uint32_t ret = 0U;
        unsigned char rsp[8];
        bzero(rsp, sizeof(rsp));
        if (nblk >= 1U && lv[0].len >= 188U) {
            const unsigned char *req = lv[0].data;
            uint8_t cmd = req[0], seq = req[1], ver = req[4], nset = req[5];
            rsp[1] = seq;
            if (cmd == 1U) { /* INIT (ver=3) */
                g_md.amms_copy_done = 0;
                g_md.amms_set_total = nset;
                rsp[4] = 3U;
                int ok = (ver == 3U && nset <= 15U && g_md.drdi_buf != NULL);
                for (unsigned i = 0; ok && i < nset; ++i) {
                    uint32_t soff = pmd_rd32(req + 8U + i * 8U);
                    uint32_t slen = pmd_rd32(req + 12U + i * 8U);
                    if (soff > g_md.drdi_len || slen > g_md.drdi_len - soff) ok = 0;
                }
                if (!ok) { rsp[0] = 0xFFU; rsp[6] = 0xFFU; ret = 0xFFFFFFFFU; }
                printf("YukinoXNU: MODEM AMMS INIT seq=%u ver=%u sets=%u drdi=%u ok=%d\n",
                       seq, ver, nset, g_md.drdi_len, ok);
            } else if (cmd == 2U) { /* COPY (ver=1) */
                g_md.amms_copy_done = (ver == 1U);
                rsp[4] = (ver == 1U) ? 0U : 0xFFU;
                struct pmd_smem_region *dr = &g_md.plan.reg[PMD_SMEM_MD_DRDI];
                if (g_md.drdi_buf && dr->present && dr->size && dr->ap_off + dr->size <= g_md.plan.nc_size) {
                    unsigned count = g_md.amms_set_total;
                    if (count > 15U) count = 15U;
                    for (unsigned i = 0; i < count; ++i) {
                        uint32_t src = pmd_rd32(req + 8U + i * 12U);
                        uint32_t dst = pmd_rd32(req + 12U + i * 12U);
                        uint32_t cln = pmd_rd32(req + 16U + i * 12U);
                        if (!cln) continue;
                        if (src <= g_md.drdi_len && cln <= g_md.drdi_len - src &&
                            dst <= dr->size && cln <= dr->size - dst) {
                            volatile unsigned char *vp = (volatile unsigned char *)(g_md.nc_va + dr->ap_off + dst);
                            for (uint32_t k = 0; k < cln; ++k) vp[k] = g_md.drdi_buf[src + k];
                        }
                    }
                    __asm__ volatile("dsb sy" ::: "memory");
                }
            }
        } else {
            ret = (uint32_t)-2;
        }
        pmd_lv_append(rep, sizeof(rep), &rpos, &ret, 4U);
        pmd_lv_append(rep, sizeof(rep), &rpos, rsp, sizeof(rsp));
        md_rpc_send(rsv, op, 2U, rep, rpos);
        break;
    }
    case 0x4015U: { /* IPC_RPC_SAVE_MD_CAPID */
        uint32_t ok = 0U;
        pmd_lv_append(rep, sizeof(rep), &rpos, &ok, 4U);
        md_rpc_send(rsv, op, 1U, rep, rpos);
        break;
    }
    default: {
        uint32_t err = (uint32_t)-1;
        pmd_lv_append(rep, sizeof(rep), &rpos, &err, 4U);
        md_rpc_send(rsv, op, 1U, rep, rpos);
        break;
    }
    }
}

/* ---- CCCI_SYSTEM (ch2 RX -> ch3 TX, Q0) ---- */

static void md_handle_sysmsg(const unsigned char *pkt, uint32_t len)
{
    if (len < 16U) return;
    uint32_t msg_id = pmd_rd32(pkt + 4U);
    uint32_t rsv    = pmd_rd32(pkt + 12U);
    g_md.sys_cnt++;
    if (msg_id == 0x105U) { /* MD_GET_BATTERY_INFO -> reply 3900 mV */
        md_ccif_tx(PMD_CCIF_Q_CTRL, PMD_CH_SYSTEM_TX, 0xFFFFFFFFU, 0x105U, 3900U, NULL, 0);
    } else if (msg_id == 0x114U) { /* TEST_MSG_ID_MD2AP -> echo */
        md_ccif_tx(PMD_CCIF_Q_CTRL, PMD_CH_SYSTEM_TX, 0xFFFFFFFFU, 0x113U, rsv, NULL, 0);
    }
}

/* ---- AT RX / TX pump (CCCI ch10/12, Q5) ---- */

static int at_check_final(const char *buf, uint32_t len)
{
    /* Match complete final result lines bounded by CR/LF. */
    if (len >= 4U && !memcmp(buf + len - 4U, "OK\r\n", 4U)) {
        if (len == 4U || buf[len - 5U] == '\n' || buf[len - 5U] == '\r')
            return 1;
    }
    if (len >= 7U && !memcmp(buf + len - 7U, "ERROR\r\n", 7U)) {
        if (len == 7U || buf[len - 8U] == '\n' || buf[len - 8U] == '\r')
            return -1;
    }
    /* +CME ERROR: ...\r\n or +CMS ERROR: ...\r\n */
    if (len >= 12U && buf[len - 2U] == '\r' && buf[len - 1U] == '\n') {
        uint32_t ls = len - 2U;
        while (ls > 0U && buf[ls - 1U] != '\n' && buf[ls - 1U] != '\r') --ls;
        if (!strncmp(buf + ls, "+CME ERROR:", 11) || !strncmp(buf + ls, "+CMS ERROR:", 11))
            return -1;
    }
    return 0;
}

static void md_handle_at_rx(const unsigned char *pkt, uint32_t len)
{
    if (len <= 16U) return;
    const unsigned char *pl = pkt + 16U;
    uint32_t plen = len - 16U;

    lck_mtx_lock(&g_at_lock);
    if (g_at_active >= 0 && !g_at_done_code) {
        uint32_t room = (MD_AT_RSP_MAX - 1U) - g_at_acc_len;
        uint32_t copy = plen < room ? plen : room;
        if (copy) {
            memcpy(g_at_acc + g_at_acc_len, pl, copy);
            g_at_acc_len += copy;
            g_at_acc[g_at_acc_len] = 0;
        }
        int fin = at_check_final(g_at_acc, g_at_acc_len);
        if (fin) g_at_done_code = fin;
    }
    lck_mtx_unlock(&g_at_lock);
}

static void md_at_tick(uint32_t now_ms)
{
    char send_cmd[MD_AT_CMD_MAX];
    int do_send = 0;
    int timed_out = 0;

    lck_mtx_lock(&g_at_lock);
    if (g_at_active >= 0) {
        struct md_at_slot *s = &g_at_slots[g_at_active];
        if (g_at_done_code || (now_ms - g_at_sent_ms >= s->timeout_ms)) {
            timed_out = !g_at_done_code;
            if (s->cancelled) {
                bzero(s, sizeof(*s));
            } else {
                s->result = !g_at_done_code ? -2 : (g_at_done_code > 0 ? 0 : 1);
                memcpy(s->rsp, g_at_acc, g_at_acc_len + 1U);
                s->state = 3U;
            }
            g_at_active    = -1;
            g_at_acc_len   = 0;
            g_at_acc[0]    = 0;
            g_at_done_code = 0;
        }
    }
    if (g_at_active < 0 && g_at_online) {
        int pick = -1;
        for (unsigned i = 0; i < MD_AT_SLOTS; ++i) {
            if (g_at_slots[i].state == 1U &&
                (pick < 0 || g_at_slots[i].token < g_at_slots[pick].token))
                pick = (int)i;
        }
        if (pick >= 0) {
            g_at_slots[pick].state = 2U;
            strlcpy(send_cmd, g_at_slots[pick].cmd, sizeof(send_cmd));
            g_at_active    = pick;
            g_at_sent_ms   = now_ms;
            g_at_acc_len   = 0;
            g_at_acc[0]    = 0;
            g_at_done_code = 0;
            do_send = 1;
        }
    }
    lck_mtx_unlock(&g_at_lock);

    if (timed_out) {
        if (!g_md_diag.at_timeouts) {
            g_md_diag.first_at_busy = md_rd32(g_md.ccif_ap, CCIF_BUSY);
            g_md_diag.first_at_rch = md_rd32(g_md.ccif_ap, CCIF_RCHNUM);
            md_snapshot_ring(PMD_CCIF_Q_AT, &g_md_diag.first_at_q5);
            g_md_diag.first_at_timeout_ms = now_ms;
        }
        g_md_diag.at_timeouts++;
    }

    if (do_send) {
        uint32_t n = (uint32_t)strlen(send_cmd);
        md_ccif_tx(PMD_CCIF_Q_AT, PMD_CH_UART2_TX, 0U, 16U + n, 0U,
                   (const unsigned char *)send_cmd, n);
    }
}

/* ---- MIPC RX / TX pump (CCCI ch216/217, Q5) ---- */

static void md_handle_mipc_rx(const unsigned char *pkt, uint32_t len)
{
    if (len <= 16U + 16U) return;
    const unsigned char *f = pkt + 16U;
    uint32_t flen = len - 16U;
    if (flen > MD_MIPC_FRAME_MAX) flen = MD_MIPC_FRAME_MAX;
    uint16_t txid = (uint16_t)((unsigned)f[12] | ((unsigned)f[13] << 8));
    uint16_t mid  = (uint16_t)((unsigned)f[10] | ((unsigned)f[11] << 8));

    lck_mtx_lock(&g_mipc_lock);
    int matched = 0;
    for (unsigned i = 0; i < MD_MIPC_SLOTS; ++i) {
        if (g_mipc_slots[i].state == 2U && g_mipc_slots[i].txid == txid) {
            memcpy(g_mipc_slots[i].buf, f, flen);
            g_mipc_slots[i].len   = flen;
            g_mipc_slots[i].state = 3U;
            matched = 1;
            break;
        }
    }
    if (!matched && ((mid & 0xC000U) == 0x4000U || (mid & 0xC000U) == 0x8000U)) {
        uint32_t next = (g_mipc_ev_head + 1U) % MD_MIPC_EV_MAX;
        if (next != g_mipc_ev_tail) {
            memcpy(g_mipc_ev_buf[g_mipc_ev_head], f, flen);
            g_mipc_ev_len[g_mipc_ev_head] = flen;
            g_mipc_ev_head = next;
        }
    }
    lck_mtx_unlock(&g_mipc_lock);
}

static void md_mipc_tick(void)
{
    unsigned char frame[MD_MIPC_FRAME_MAX];
    uint32_t flen = 0;

    lck_mtx_lock(&g_mipc_lock);
    if (g_mipc_online) {
        for (unsigned i = 0; i < MD_MIPC_SLOTS; ++i) {
            if (g_mipc_slots[i].state == 1U) {
                flen = g_mipc_slots[i].len;
                memcpy(frame, g_mipc_slots[i].buf, flen);
                g_mipc_slots[i].state = 2U;
                break;
            }
        }
    }
    lck_mtx_unlock(&g_mipc_lock);

    if (flen) {
        md_ccif_tx(PMD_CCIF_Q_AT, PMD_CH_MIPC1_TX, 0U, 16U + flen, 0U, frame, flen);
    }
}

/* ---- EE decoder (MDSS_DBG printable strings) ---- */

static void md_decode_ee(const char *tag)
{
    struct pmd_smem_region *ss = &g_md.plan.reg[PMD_SMEM_RAW_MDSS_DBG];
    if (!g_md.nc_va || !ss->present || ss->ap_off + ss->size > g_md.plan.nc_size) return;

    volatile unsigned char *b = (volatile unsigned char *)(g_md.nc_va + ss->ap_off);
    printf("YukinoXNU: MODEM EE[%s] mdss_off=%x sz=%x\n", tag, ss->ap_off, ss->size);
    unsigned shown = 0;
    g_md.ee_summary[0] = 0;
    for (uint32_t o = 0; o < ss->size && shown < 16U;) {
        uint32_t n = 0;
        while (o + n < ss->size && n < 120U) {
            unsigned char c = b[o + n];
            if (c < 32U || c > 126U) break;
            ++n;
        }
        if (n >= 6U) {
            char line[124];
            for (uint32_t k = 0; k < n; ++k) line[k] = (char)b[o + k];
            line[n] = 0;
            printf("YukinoXNU: MODEM EE +%04x '%s'\n", o, line);
            if (!g_md.ee_summary[0] && (strnstr(line, ".c", sizeof(line)) || strnstr(line, "assert", sizeof(line)) || shown == 0))
                strlcpy(g_md.ee_summary, line, sizeof(g_md.ee_summary));
            ++shown;
        }
        o += n + 1U;
    }
}

/* ---- MT6895 Power-off / Power-on / Dual-view CCIF / HS1->HS2->READY ---- */

static void md_ccif_write_nbtr_tail(void)
{
    struct pmd_smem_region *ss = &g_md.plan.reg[PMD_SMEM_RAW_MDSS_DBG];
    uint32_t sram = g_md.cfg.ccif_sram_size ? g_md.cfg.ccif_sram_size : 0x200U;
    uint32_t tail = CCIF_CHDATA + sram - 12U;
    /* Pearl hardware requirement: write tail to BOTH AP and MD SRAM views! */
    md_wr32(g_md.ccif_ap, tail + 0U, PMD_NBTR_MAGIC);
    md_wr32(g_md.ccif_ap, tail + 4U, ss->md_phy);
    md_wr32(g_md.ccif_ap, tail + 8U, ss->size);
    md_wr32(g_md.ccif_md, tail + 0U, PMD_NBTR_MAGIC);
    md_wr32(g_md.ccif_md, tail + 4U, ss->md_phy);
    md_wr32(g_md.ccif_md, tail + 8U, ss->size);
}

/* infracfg_ao clock gates are in the always-on block: safe before power-on. */
static void md_ccif_clocks_on(void)
{
    md_wr32(g_md.infracfg, 0x008CU, (1U << 12) | (1U << 13) | (1U << 23) | (1U << 26));
    md_wr32(g_md.infracfg, 0x00C4U, (1U << 10) | (1U << 16) | (1U << 17) | (1U << 29));
}

/* CCIF register windows (AP 0x10209000 / MD 0x1020a000) and the shared SRAM
 * live inside the MD1 MTCMOS domain. Mainline CCCI only resets CCIF in
 * ccif_start(), which runs AFTER power_on() and let_md_go(). Touching either
 * view while MD1 is unpowered stalls the AP AXI path outright, so this must
 * run with MTCMOS already up and the MD CPU still held in reset. */
static void md_ccif_hw_prepare(void)
{
    /* CCIF SW reset via infracfg_ao +0x150/+0x154 BIT(8). */
    md_wr32(g_md.infracfg, 0x0150U, 1U << 8);
    delay_for_interval(20U, NSEC_PER_USEC);
    md_wr32(g_md.infracfg, 0x0154U, 1U << 8);

    uint32_t sram = g_md.cfg.ccif_sram_size ? g_md.cfg.ccif_sram_size : 0x200U;
    for (uint32_t o = 0; o < sram; o += 4U) {
        md_wr32(g_md.ccif_ap, CCIF_CHDATA + o, 0U);
        md_wr32(g_md.ccif_md, CCIF_CHDATA + o, 0U);
    }
    md_wr32(g_md.ccif_ap, CCIF_ACK, 0xFFFFFFFFU);
    md_wr32(g_md.ccif_ap, CCIF_IRQ0_MASK, 0xFFFFFFFFU);
    md_wr32(g_md.ccif_ap, CCIF_IRQ1_MASK, 0xFFFFFFFFU);
    md_ccif_write_nbtr_tail();
}

static int md_bus_prot_wait(uint32_t sta_off, uint32_t mask, uint32_t expect)
{
    for (unsigned i = 0; i < 10000U; ++i) {
        if ((md_rd32(g_md.infracfg, sta_off) & mask) == expect) return 0;
        delay_for_interval(10U, NSEC_PER_USEC);
    }
    return -1;
}

static int md_mt6895_power_cycle_and_boot(void)
{
    uint64_t r[4] = {0};

    /* 1. Poll BROM CHECK_DONE (up to 2 s). */
    MD_STAGE_P(20); /* power: BROM CHECK_DONE poll (SMC, no MMIO) */
    uint64_t brom_rc = ~0ULL;
    for (unsigned i = 0; i < 100U; ++i) {
        brom_rc = md_smc(MTK_SIP_CCCI_CONTROL, CCCI_REQ_POWER_CONFIG, MD_PWR_CHECK_DONE, 0, r);
        if (brom_rc == 0ULL) break;
        md_sleep_ms(20U);
    }
    uint64_t fl[4] = {0}, bs[4] = {0};
    md_smc(MTK_SIP_CCCI_CONTROL, CCCI_REQ_POWER_CONFIG, MD_PWR_CHECK_FLAG, 0, fl);
    md_smc(MTK_SIP_CCCI_CONTROL, CCCI_REQ_POWER_CONFIG, MD_PWR_BOOT_STATUS, 0, bs);
    printf("YukinoXNU: MODEM BROM check=%llu flags=%llx/%llx/%llx/%llx boot_sta=%llx/%llx\n",
           (unsigned long long)brom_rc,
           (unsigned long long)fl[0], (unsigned long long)fl[1],
           (unsigned long long)fl[2], (unsigned long long)fl[3],
           (unsigned long long)bs[1], (unsigned long long)bs[2]);

    /* 2. Power off MD first (exact mt6895-mainline md_cd_power_off). */
    MD_STAGE_P(21); /* power: AOC2.5 -> AOC1.0 sequencer revert */
    if (g_md.cfg.power_flow_config & 0x4U) {
        md_wr32(g_md.aoc, 0x204U, 0U);
        for (unsigned ms = 0; ms < 1000U; ++ms) {
            if (md_rd32(g_md.aoc, 0x310U) == 0x01010001U) break;
            md_sleep_ms(1U);
        }
        md_wr32(g_md.aoc, 0x208U, 0x0005000DU);
        printf("YukinoXNU: MODEM AOC reverted sta=%08x mux=%08x\n",
               md_rd32(g_md.aoc, 0x310U), md_rd32(g_md.aoc, 0x208U));
    }

    /* Bus protect ON -> MTCMOS PWR_ON=0 -> extb iso -> PWR_RST_B=0 */
    MD_STAGE_P(22); /* power: bus protect ON (infracfg_ao always-on) */
    md_wr32(g_md.infracfg, 0x0C54U, 1U << 9);
    md_bus_prot_wait(0x0C5CU, 1U << 9, 1U << 9);
    md_wr32(g_md.infracfg, 0x0C44U, 1U << 28);
    md_bus_prot_wait(0x0C4CU, 1U << 28, 1U << 28);
    md_wr32(g_md.infracfg, 0x0C64U, (1U << 17) | (1U << 16));
    md_bus_prot_wait(0x0C6CU, (1U << 17) | (1U << 16), (1U << 17) | (1U << 16));

    MD_STAGE_P(23); /* power: SPM MTCMOS off + topckgen md1_clk_mod */
    md_wr32(g_md.spm, 0xE00U, md_rd32(g_md.spm, 0xE00U) & ~(1U << 2));
    for (unsigned i = 0; i < 10000U && (md_rd32(g_md.spm, 0xF34U) & 1U); ++i)
        delay_for_interval(10U, NSEC_PER_USEC);
    md_wr32(g_md.spm, 0xF2CU, md_rd32(g_md.spm, 0xF2CU) | 0x3U);
    md_wr32(g_md.spm, 0xE00U, md_rd32(g_md.spm, 0xE00U) & ~1U);

    md_smc(MTK_SIP_CCCI_CONTROL, CCCI_REQ_FLIGHT_MODE, 1ULL, 0, r);
    md_wr32(g_md.topckgen, 0x0U, md_rd32(g_md.topckgen, 0x0U) | 0x300U);
    md_sleep_ms(5U);

    /* 3. Power on MD (exact mt6895-mainline md_cd_power_on). */
    MD_STAGE_P(24); /* power: topckgen release + MTCMOS on + PWR_ACK */
    md_wr32(g_md.topckgen, 0x0U, md_rd32(g_md.topckgen, 0x0U) & ~0x300U);
    md_smc(MTK_SIP_CCCI_CONTROL, CCCI_REQ_FLIGHT_MODE, 0ULL, 0, r);

    /* Release extb iso -> PWR_RST_B=1 FIRST -> PWR_ON=1 -> wait ACK -> bus protect OFF */
    md_wr32(g_md.spm, 0xF2CU, md_rd32(g_md.spm, 0xF2CU) & ~0x3U);
    md_wr32(g_md.spm, 0xE00U, md_rd32(g_md.spm, 0xE00U) | 1U);
    delay_for_interval(10U, NSEC_PER_USEC);
    md_wr32(g_md.spm, 0xE00U, md_rd32(g_md.spm, 0xE00U) | (1U << 2));
    int pwr_ok = 0;
    for (unsigned i = 0; i < 10000U; ++i) {
        if (md_rd32(g_md.spm, 0xF34U) & 1U) { pwr_ok = 1; break; }
        delay_for_interval(10U, NSEC_PER_USEC);
    }
    md_wr32(g_md.infracfg, 0x0C68U, (1U << 17) | (1U << 16));
    md_wr32(g_md.infracfg, 0x0C48U, 1U << 28);
    md_wr32(g_md.infracfg, 0x0C58U, 1U << 9);
    printf("YukinoXNU: MODEM MTCMOS on ok=%d pwr_con=%08x pwr_sta=%08x\n",
           pwr_ok, md_rd32(g_md.spm, 0xE00U), md_rd32(g_md.spm, 0xF34U));
    if (!pwr_ok) return -1;

    /* 4. MTCMOS is up and the MD CPU is still held in reset: this is the only
     * safe window to reset/clear the MD1-owned CCIF windows and SRAM, and to
     * program DPMAIF v3 (its PD window is also in the MD domain). Then hand
     * the boot vector to TF-A to release the MD core. */
    MD_STAGE_P(25); /* power: CCIF reset/clear + nbtr tail (MD1 view, in reset) */
    md_ccif_hw_prepare();
    MD_STAGE_P(26); /* power: DPMAIF v3 program (PD window, in reset) */
    {
        int drc = pearl_dpmaif_init_hw(&g_md.cfg, g_md.plan.md_bank0_phy);
        if (drc) printf("YukinoXNU: MODEM DPMAIF init rc=%d (control plane continues)\n", drc);
    }
    MD_STAGE_P(27); /* power: MD_KERNEL_BOOT_UP (release MD core) */
    md_smc(MTK_SIP_CCCI_CONTROL, CCCI_REQ_POWER_CONFIG, MD_PWR_KERNEL_BOOT_UP, 0, r);
    printf("YukinoXNU: MODEM KERNEL_BOOT_UP ret=%llu s0=%llx s1=%llx slave=%llu\n",
           (unsigned long long)r[0], (unsigned long long)r[1],
           (unsigned long long)r[2], (unsigned long long)r[3]);
    g_md.first_power_on = 1;
    MD_STAGE_P(28); /* MD core released; caller now waits for HS1 */
    return 0;
}

static void md_run_ready_selftest(void)
{
    static const char *const cmds[] = {
        "ATE0\r", "AT+CMEE=1\r", "AT+CGMI\r", "AT+CGMM\r",
        "AT+CPIN?\r", "AT+COPS?\r", "AT+CSQ\r"
    };
    char rsp[512];
    for (unsigned i = 0; i < sizeof(cmds) / sizeof(cmds[0]); ++i) {
        rsp[0] = 0;
        int rc = pearl_modem_at_exec(cmds[i], rsp, sizeof(rsp), 4000U);
        /* Sanitize CR/LF for compact single-line boot log. */
        for (char *p = rsp; *p; ++p)
            if (*p == '\r' || *p == '\n') *p = ' ';
        printf("YukinoXNU: MODEM AT '%.*s' rc=%d -> %s\n",
               (int)(strlen(cmds[i]) - 1U), cmds[i], rc, rsp);
    }
}

static void md_selftest_thread(void *arg, wait_result_t wr)
{
    (void)arg; (void)wr;
    md_sleep_ms(1500U);
    if (g_md.state == PEARL_MD_READY)
        md_run_ready_selftest();
}

static void md_owner_thread(void *arg, wait_result_t wr)
{
    (void)wr;
    /* arg == (void*)1 means "spawned by an explicit `modem start`": skip the
     * boot-time settle delay and begin immediately. */
    int manual = (arg != NULL);
    int auto_run = manual ? 0 : 1;
    if (!manual) PE_parse_boot_argn("mdauto", &auto_run, sizeof(auto_run));

    g_md.owner_running = 1;
    g_md.owner_done = 0;
    g_md.owner_err = 0;
    MD_STAGE(1); /* owner entered: waiting for the start trigger */
    if (manual) {
        /* already triggered by the caller */
    } else
    if (auto_run) {
        /* Let Display, UFS, and USB CDC settle so every log line streams live. */
        md_sleep_ms(8000U);
        if (!g_md.started) g_md.started = 1;
    } else {
        while (!g_md.started) md_sleep_ms(200U);
    }

    MD_STAGE(2); /* triggered, validating the ADT contract */
    if (!g_md.have_cfg) {
        printf("YukinoXNU: MODEM no /yukino-modem ADT config; inactive\n");
        g_md.owner_done = 1;
        return;
    }

    g_md.state = PEARL_MD_BOOTING;
    printf("YukinoXNU: MODEM owner awake auto=%d started=%d cfg=%d\n",
           auto_run, g_md.started, g_md.have_cfg);
    printf("YukinoXNU: MODEM start tag=%llx nc=%llx(%x) c=%llx(%x) bank0=%llx ccif=%llx dpmaif=%llx\n",
           (unsigned long long)g_md.cfg.tag.base,
           (unsigned long long)g_md.cfg.nc_smem.base, (unsigned)g_md.cfg.nc_smem.size,
           (unsigned long long)g_md.cfg.c_smem.base, (unsigned)g_md.cfg.c_smem.size,
           (unsigned long long)(g_md.cfg.md_mem_count ? g_md.cfg.md_mem[0].base : 0),
           (unsigned long long)g_md.cfg.ccif_ap_base,
           (unsigned long long)g_md.cfg.dpmaif_ao_base);

    /* Map SoC control registers. ccif_ap / ccif_md are the MD1-owned CCIF
     * windows; mapping them is a pure VA allocation (no MMIO access), so it is
     * safe here. Only md_ccif_hw_prepare() actually touches them. */
    MD_STAGE(3);
    if (!g_md.topckgen) g_md.topckgen = ml_io_map(MT6895_TOPCKGEN_PHYS, 0x1000U);
    if (!g_md.infracfg) g_md.infracfg = ml_io_map(MT6895_INFRACFG_PHYS, 0x1000U);
    if (!g_md.gpio)     g_md.gpio     = ml_io_map(MT6895_GPIO_PHYS,     0x1000U);
    if (!g_md.spm)      g_md.spm      = ml_io_map(MT6895_SPM_PHYS,      0x1000U);
    if (!g_md.aoc)      g_md.aoc      = ml_io_map(MT6895_AOC_PHYS,      0x1000U);
    MD_SUB(1);
    if (!g_md.ccif_ap) g_md.ccif_ap = ml_io_map((vm_offset_t)g_md.cfg.ccif_ap_base, 0x1000U);
    if (!g_md.ccif_md) g_md.ccif_md = ml_io_map((vm_offset_t)g_md.cfg.ccif_md_base, 0x1000U);
    MD_SUB(2);
    if (!g_md.topckgen || !g_md.infracfg || !g_md.spm || !g_md.aoc ||
        !g_md.ccif_ap || !g_md.ccif_md) {
        printf("YukinoXNU: MODEM MMIO map failed\n");
        g_md.state = PEARL_MD_OFF;
        g_md.owner_err = -3;
        g_md.owner_done = 1;
        return;
    }

    /* ml_io_unmap frees from kernel_map. Use a removable WC mapping so the
     * allocation belongs to that map, as with the other shared RAM users. */
    uint32_t tsz = (uint32_t)g_md.cfg.tag.size;
    if (tsz > 0x10000U) tsz = 0x10000U;
    unsigned char *tag_copy = NULL;
    if (tsz) {
        MD_SUB(3);
        vm_offset_t tag_va = ml_io_map_unmappable((vm_offset_t)g_md.cfg.tag.base, tsz,
                                                  VM_WIMG_WCOMB);
        if (tag_va) {
            MD_SUB(4);
            tag_copy = kalloc_data(tsz, Z_WAITOK);
            if (tag_copy) {
                for (uint32_t i = 0; i < tsz; ++i)
                    tag_copy[i] = *(volatile unsigned char *)(tag_va + i);
            }
            MD_SUB(5);
            md_unmap_shared_ram(tag_va, tsz);
        }
    }
    MD_SUB(6);
    pmd_build_mem_plan(&g_md.cfg, tag_copy, tag_copy ? tsz : 0, &g_md.plan);
    if (tag_copy) kfree_data(tag_copy, tsz);
    printf("YukinoXNU: MODEM tags=%u bank0=%llx(%x) nc=%llx->%08x(%x) c=%llx->%08x(%x) nvram=%llx(%x) ccb_ctrl=%x\n",
           g_md.plan.tag_count,
           (unsigned long long)g_md.plan.md_bank0_phy, g_md.plan.md_bank0_size,
           (unsigned long long)g_md.plan.nc_ap_phy, g_md.plan.nc_md_base, g_md.plan.nc_size,
           (unsigned long long)g_md.plan.c_ap_phy, g_md.plan.c_md_base, g_md.plan.c_size,
           (unsigned long long)g_md.plan.reg[PMD_SMEM_MD_NVRAM_CACHE].ap_phy,
           g_md.plan.reg[PMD_SMEM_MD_NVRAM_CACHE].size,
           g_md.plan.reg[PMD_SMEM_RAW_CCB_CTRL].ap_off);

    /* Load UFS assets (md1drdi, NVRAM cache, RO ext4 partitions). */
    MD_STAGE(4); /* UFS: md1drdi from md1img_a */
    md_load_drdi_from_ufs();
    MD_SUB(1);   /* UFS: NVRAM cache into SMEM */
    md_fill_nvram_cache();
    MD_SUB(2);   /* UFS: RO ext4 protect1/protect2/nvdata */
    md_open_fs_partitions();

    /* Keep the Bank4 NC SMEM mapping for the driver lifetime. */
    MD_STAGE(5);
    if (!g_md.nc_va)
        g_md.nc_va = ml_io_map_unmappable((vm_offset_t)g_md.plan.nc_ap_phy,
                                         g_md.plan.nc_size, VM_WIMG_WCOMB);
    if (!g_md.nc_va) {
        printf("YukinoXNU: MODEM nc_smem map failed\n");
        g_md.state = PEARL_MD_OFF;
        g_md.owner_err = -5;
        g_md.owner_done = 1;
        return;
    }

    /* Clear NC regions without NCLR_FIRST, init CCB control page & CCIF rings. */
    for (unsigned id = 0; id < PMD_SMEM_MAX; ++id) {
        struct pmd_smem_region *r = &g_md.plan.reg[id];
        if (!r->present || (r->flags & (PMD_SMF_CACHEABLE | PMD_SMF_NCLR_FIRST))) continue;
        if (!r->size || r->ap_off + r->size > g_md.plan.nc_size) continue;
        volatile unsigned char *p = (volatile unsigned char *)(g_md.nc_va + r->ap_off);
        for (uint32_t k = 0; k < r->size; ++k) p[k] = 0;
    }
    {
        struct pmd_smem_region *ccb = &g_md.plan.reg[PMD_SMEM_RAW_CCB_CTRL];
        if (ccb->present && ccb->ap_off + PMD_CCB_CTRL_BYTES <= g_md.plan.nc_size) {
            unsigned char ccb_page[PMD_CCB_CTRL_BYTES];
            pmd_init_ccb_ctrl_page(ccb_page, sizeof(ccb_page));
            volatile unsigned char *dst = (volatile unsigned char *)(g_md.nc_va + ccb->ap_off);
            for (uint32_t k = 0; k < sizeof(ccb_page); ++k) dst[k] = ccb_page[k];
            printf("YukinoXNU: MODEM CCB control page initialized (%u entries at nc+%x)\n",
                   PMD_CCB_CONFIG_COUNT, ccb->ap_off);
        }
    }
    MD_STAGE(6); /* CCB control page + gen98 CCIF rings in AP-owned nc_smem */
    if (pmd_init_ccif_rings((unsigned char *)g_md.nc_va, g_md.plan.nc_size,
                            &g_md.plan, g_md.q_norm, g_md.q_exp)) {
        printf("YukinoXNU: MODEM CCIF ring init failed\n");
        g_md.state = PEARL_MD_OFF;
        g_md.owner_err = -6;
        g_md.owner_done = 1;
        return;
    }
    __asm__ volatile("dsb sy" ::: "memory");

    /* infracfg_ao gates are always-on: enable them now. The CCIF register
     * windows and SRAM themselves belong to the MD1 domain and are only
     * touched inside md_ccif_hw_prepare(), after MTCMOS is up. */
    MD_STAGE(7);
    md_ccif_clocks_on();
    pearl_dpmaif_set_rx(md_dpmaif_rx_hook);

    g_md.assert_bit = 1;
    g_md.exp_mode   = 0;
    MD_STAGE(8); /* AOC revert -> SPM MTCMOS -> CCIF/DPMAIF -> KERNEL_BOOT_UP */
    if (md_mt6895_power_cycle_and_boot()) {
        printf("YukinoXNU: MODEM power-on failed\n");
        g_md.state = PEARL_MD_OFF;
        g_md.owner_err = -8;
        g_md.owner_done = 1;
        return;
    }

    /* DPMAIF v3 was already brought up inside the power sequence, while the MD
     * core was still held in reset. Nothing to do here beyond the HS1 wait. */

    /* Wait for HS1 (D2H_SRAM bit 15) up to 15 seconds. */
    MD_STAGE(9);
    int hs1_ok = 0;
    for (unsigned ms = 0; ms < 15000U; ms += 5U) {
        uint32_t rch = md_rd32(g_md.ccif_ap, CCIF_RCHNUM);
        if (rch & (1U << PMD_CCIF_D2H_SRAM)) {
            md_wr32(g_md.ccif_ap, CCIF_ACK, 1U << PMD_CCIF_D2H_SRAM);
            uint32_t d1   = md_rd32(g_md.ccif_ap, CCIF_CHDATA + 4U);
            uint32_t rsv  = md_rd32(g_md.ccif_ap, CCIF_CHDATA + 12U);
            uint32_t head = md_rd32(g_md.ccif_ap, CCIF_CHDATA + 16U);
            printf("YukinoXNU: MODEM HS1 at %u ms d1=%08x rsv=%08x head=%08x\n",
                   ms, d1, rsv, head);
            if (head == PMD_MD_QUERY_MAGIC) {
                unsigned char md_ft[64];
                for (unsigned i = 0; i < 64U; i += 4U) {
                    uint32_t w = md_rd32(g_md.ccif_ap, CCIF_CHDATA + 20U + i);
                    md_ft[i + 0U] = (unsigned char)(w & 0xFFU);
                    md_ft[i + 1U] = (unsigned char)((w >> 8) & 0xFFU);
                    md_ft[i + 2U] = (unsigned char)((w >> 16) & 0xFFU);
                    md_ft[i + 3U] = (unsigned char)((w >> 24) & 0xFFU);
                }
                unsigned char rt_buf[0x800];
                unsigned char ap_q[156];
                lk_u32 rt_used = 0;
                uint32_t rnd = 0;
                read_random(&rnd, sizeof(rnd));
                clock_sec_t sec = 0;
                clock_usec_t usec = 0;
                clock_get_calendar_microtime(&sec, &usec);
                int brc = pmd_build_runtime_data(&g_md.plan, md_ft, rnd, (uint64_t)sec,
                                                 rt_buf, sizeof(rt_buf), &rt_used, ap_q);
                if (!brc) {
                    struct pmd_smem_region *rt = &g_md.plan.reg[PMD_SMEM_RAW_RUNTIME_DATA];
                    volatile unsigned char *dst = (volatile unsigned char *)(g_md.nc_va + rt->ap_off);
                    for (uint32_t k = 0; k < sizeof(rt_buf); ++k) dst[k] = rt_buf[k];
                    __asm__ volatile("dsb sy" ::: "memory");

                    /* Write up_header (+0xF0) + ap_query_md_feature_v2_1 (+0x100, 156B) */
                    md_wr32(g_md.ccif_ap, CCIF_CHDATA + 0xF0U, 0U);
                    md_wr32(g_md.ccif_ap, CCIF_CHDATA + 0xF4U, 16U + 156U);
                    md_wr32(g_md.ccif_ap, CCIF_CHDATA + 0xF8U, PMD_CH_CONTROL_TX);
                    md_wr32(g_md.ccif_ap, CCIF_CHDATA + 0xFCU, PMD_INIT_CHK_ID);
                    for (unsigned i = 0; i < 156U; i += 4U)
                        md_wr32(g_md.ccif_ap, CCIF_CHDATA + 0x100U + i, pmd_rd32(ap_q + i));
                    md_ccif_send_ch(PMD_CCIF_H2D_SRAM);
                    g_md.state = PEARL_MD_HS1;
                    hs1_ok = 1;
                    printf("YukinoXNU: MODEM runtime data sent (%u B at md %08x)\n",
                           rt_used, rt->md_phy);
                } else {
                    printf("YukinoXNU: MODEM build_runtime_data failed %d\n", brc);
                }
            }
            break;
        }
        md_sleep_ms(5U);
    }
    if (!hs1_ok) {
        uint64_t bs[4] = {0};
        md_smc(MTK_SIP_CCCI_CONTROL, CCCI_REQ_POWER_CONFIG, MD_PWR_BOOT_STATUS, 0, bs);
        printf("YukinoXNU: MODEM HS1 timeout rch=%08x boot_sta=%llx/%llx\n",
               md_rd32(g_md.ccif_ap, CCIF_RCHNUM),
               (unsigned long long)bs[1], (unsigned long long)bs[2]);
        md_decode_ee("HS1_TIMEOUT");
        g_md.state = PEARL_MD_EXCEPTION;
        return;
    }

    /* Main single-owner CCIF + RPC + FS + AT + MIPC + DPMAIF loop. */
    MD_STAGE(40); /* main loop: HS1 done, servicing CCIF queues */
    static unsigned char pkt[4096];
    uint32_t t0 = md_now_ms();
    uint32_t last_stat = t0;
    int sent_110 = 0;

    for (;;) {
        uint32_t now = md_now_ms();
        g_md_diag.loop_ms = now;
        g_md_diag.loops++;
        g_md_diag.phase = 1U; /* CCIF receive register / acknowledge */
        uint32_t rch = md_rd32(g_md.ccif_ap, CCIF_RCHNUM);
        if (rch) md_wr32(g_md.ccif_ap, CCIF_ACK, rch);

        if (rch >> 16) {
            g_md.ee_bits |= (rch >> 16);
            printf("YukinoXNU: MODEM exception rch=%08x at %u ms\n", rch, now - t0);
            lck_mtx_lock(&g_at_lock); g_at_online = 0; lck_mtx_unlock(&g_at_lock);
            lck_mtx_lock(&g_mipc_lock); g_mipc_online = 0; lck_mtx_unlock(&g_mipc_lock);
            g_md.state = PEARL_MD_EXCEPTION;
            if (rch & (1U << PMD_CCIF_EX_INIT)) {
                md_decode_ee("EX_INIT");
                md_ccif_send_ch(PMD_CCIF_EX_INIT);
            }
            if (rch & (1U << PMD_CCIF_EX_CLR_DONE)) {
                g_md.exp_mode = 1;
                md_ccif_send_ch(PMD_CCIF_EX_CLEARQ);
            }
            if (rch & (1U << PMD_CCIF_EX_ALLQ_RST)) {
                md_decode_ee("ALLQ_RESET");
            }
        }

        int work = 0;
        for (unsigned qi = 0; qi < PMD_CCIF_Q_NUM; ++qi) {
            g_md_diag.phase = 2U; /* read queue */
            g_md_diag.queue = qi;
            struct pmd_ring_desc *q = g_md.exp_mode ? &g_md.q_exp[qi] : &g_md.q_norm[qi];
            if (!q->rx_len) continue;
            for (unsigned burst = 0; burst < 32U; ++burst) {
                lk_u32 plen = 0;
                int rc = pmd_ring_read((volatile unsigned char *)g_md.nc_va, q,
                                       pkt, sizeof(pkt), &plen);
                if (rc <= 0) {
                    if (rc < 0) {
                        if (!g_md_diag.rx_errors) {
                            g_md_diag.first_rx_error = rc;
                            g_md_diag.first_rx_error_q = qi;
                            md_snapshot_ring(qi, &g_md_diag.first_rx_ring);
                            g_md_diag.first_rx_error_ms = now;
                        }
                        g_md_diag.rx_errors++;
                    }
                    break;
                }
                work = 1;
                g_md.rx_pkts++;
                if (plen < 16U) continue;
                uint32_t d1  = pmd_rd32(pkt + 4U);
                uint32_t ch  = pmd_rd32(pkt + 8U) & 0xFFFFU;
                uint32_t rsv = pmd_rd32(pkt + 12U);
                g_md_diag.last_rx_ms = now;
                g_md_diag.last_rx_ch = ch;
                g_md_diag.last_rx_seq = pmd_rd32(pkt + 8U) >> 16;
                g_md_diag.last_rx_len = plen;
                g_md_diag.phase = 3U; /* dispatch last_rx_ch */

                if (ch == PMD_CH_CONTROL_RX && g_md.state != PEARL_MD_READY &&
                    d1 == 0U && rsv != PMD_INIT_CHK_ID) {
                    g_md.state      = PEARL_MD_READY;
                    g_md.assert_bit = 0;
                    g_md.ready_ms   = now;
                    lck_mtx_lock(&g_at_lock); g_at_online = 1; lck_mtx_unlock(&g_at_lock);
                    lck_mtx_lock(&g_mipc_lock); g_mipc_online = 1; lck_mtx_unlock(&g_mipc_lock);
                    printf("YukinoXNU: MODEM HS2 -> READY at %u ms (rpc=%u fs=%u rx=%u tx=%u)\n",
                           now - t0, g_md.rpc_cnt, g_md.fs_cnt, g_md.rx_pkts, g_md.tx_pkts);
                    thread_t st;
                    if (kernel_thread_start(md_selftest_thread, NULL, &st) == KERN_SUCCESS)
                        thread_deallocate(st);
                } else if (ch == PMD_CH_RPC_RX) {
                    md_handle_rpc(pkt, plen);
                } else if (ch == PMD_CH_FS_RX) {
                    md_handle_fs(pkt, plen);
                } else if (ch == PMD_CH_SYSTEM_RX) {
                    md_handle_sysmsg(pkt, plen);
                } else if (ch == PMD_CH_UART2_RX) {
                    md_handle_at_rx(pkt, plen);
                } else if (ch == PMD_CH_MIPC1_RX) {
                    md_handle_mipc_rx(pkt, plen);
                }
            }
        }

        if (g_md.state == PEARL_MD_READY) {
            if (!sent_110 && (now - g_md.ready_ms >= 830U)) {
                sent_110 = 1;
                md_ccif_tx(PMD_CCIF_Q_CTRL, PMD_CH_SYSTEM_TX, 0xFFFFFFFFU, 0x110U, 0U, NULL, 0);
            }
            g_md_diag.phase = 4U;
            md_at_tick(now);
            g_md_diag.phase = 5U;
            md_mipc_tick();
            g_md_diag.phase = 6U;
            pearl_dpmaif_poll();
        }

        if (now - g_md_diag.sample_ms >= 250U) {
            g_md_diag.phase = 7U; /* sample transport, no acknowledgement */
            md_snapshot_transport(now);
        }

        if (now - last_stat >= 15000U) {
            last_stat = now;
            if (g_md.state != PEARL_MD_READY) {
                printf("YukinoXNU: MODEM state=%d rx=%u tx=%u rpc=%u fs=%u ee=%x\n",
                       g_md.state, g_md.rx_pkts, g_md.tx_pkts, g_md.rpc_cnt, g_md.fs_cnt, g_md.ee_bits);
            }
        }

        g_md_diag.phase = 8U; /* idle / next iteration */
        if (!work) md_sleep_ms(2U);
    }
}

/* ---- Public kernel API ---- */

void pearl_modem_init(void)
{
    DTEntry node;
    const void *val = NULL;
    unsigned sz = 0;
    if (SecureDTLookupEntry(NULL, "/yukino-modem", &node) == kSuccess &&
        SecureDTGetProperty(node, "config", &val, &sz) == kSuccess &&
        sz == sizeof(g_md.cfg)) {
        memcpy(&g_md.cfg, val, sizeof(g_md.cfg));
        g_md.have_cfg = 1;
        printf("YukinoXNU: MODEM ADT ready tag=%llx nc=%llx c=%llx md_en=%u gen=%u\n",
               (unsigned long long)g_md.cfg.tag.base,
               (unsigned long long)g_md.cfg.nc_smem.base,
               (unsigned long long)g_md.cfg.c_smem.base,
               g_md.cfg.md_enabled, g_md.cfg.md_generation);
    } else {
        printf("YukinoXNU: MODEM /yukino-modem ADT absent\n");
    }

    thread_t t;
    if (kernel_thread_start(md_owner_thread, NULL, &t) == KERN_SUCCESS) {
        g_md.started = 0;          /* auto mode waits for the settle delay */
        thread_deallocate(t);
    }
}

/* Keep legacy symbol name so IOKitBSDInit / host test contracts stay clean. */
void pearl_modem_probe(void)
{
    pearl_modem_init();
}

int pearl_modem_start(void)
{
    if (!g_md.have_cfg) return -1;
    g_md.started = 1;

    /* The owner thread is single-shot: once it returns (completed bring-up,
     * cleared stop point, or abort) nothing polls CCIF any more. `modem start`
     * has to republish the owner, otherwise the trace registers keep reporting
     * the previous run's final stage and every retry looks identical. */
    if (g_md.owner_running) return 0;

    thread_t t;
    if (kernel_thread_start(md_owner_thread, (void *)1, &t) != KERN_SUCCESS)
        return -2;
    thread_deallocate(t);
    return 0;
}

int pearl_modem_get_state(void) { return g_md.state; }
int pearl_modem_at_online(void) { return g_at_online; }
int pearl_modem_mipc_online(void) { return g_mipc_online; }

lk_u64 pearl_modem_at_submit(const char *cmd, lk_u32 timeout_ms)
{
    if (!cmd || timeout_ms < 100U || timeout_ms > 60000U) return 0;
    size_t n = strlen(cmd);
    if (n < 2U || n + 2U > MD_AT_CMD_MAX) return 0;

    uint64_t tok = 0;
    lck_mtx_lock(&g_at_lock);
    if (g_at_online) {
        for (unsigned i = 0; i < MD_AT_SLOTS; ++i) {
            if (!g_at_slots[i].state) {
                bzero(&g_at_slots[i], sizeof(g_at_slots[i]));
                tok = ++g_at_next_tok;
                if (!tok) tok = ++g_at_next_tok;
                g_at_slots[i].token      = tok;
                g_at_slots[i].timeout_ms = timeout_ms;
                memcpy(g_at_slots[i].cmd, cmd, n);
                if (cmd[n - 1U] != '\r') g_at_slots[i].cmd[n++] = '\r';
                g_at_slots[i].cmd[n] = 0;
                g_at_slots[i].state = 1U;
                break;
            }
        }
    }
    lck_mtx_unlock(&g_at_lock);
    return tok;
}

int pearl_modem_at_take(lk_u64 token, char *resp, lk_u32 cap, int *result)
{
    if (!token || !resp || !cap || !result) return -1;
    int found = -1;
    lck_mtx_lock(&g_at_lock);
    for (unsigned i = 0; i < MD_AT_SLOTS; ++i) {
        if (g_at_slots[i].state && g_at_slots[i].token == token) {
            found = 0;
            if (g_at_slots[i].state == 3U) {
                strlcpy(resp, g_at_slots[i].rsp, cap);
                *result = g_at_slots[i].result;
                bzero(&g_at_slots[i], sizeof(g_at_slots[i]));
                found = 1;
            }
            break;
        }
    }
    lck_mtx_unlock(&g_at_lock);
    return found;
}

void pearl_modem_at_cancel(lk_u64 token)
{
    lck_mtx_lock(&g_at_lock);
    for (unsigned i = 0; i < MD_AT_SLOTS; ++i) {
        if (g_at_slots[i].state && g_at_slots[i].token == token) {
            if (g_at_slots[i].state == 2U) g_at_slots[i].cancelled = 1;
            else bzero(&g_at_slots[i], sizeof(g_at_slots[i]));
            break;
        }
    }
    lck_mtx_unlock(&g_at_lock);
}

int pearl_modem_at_exec(const char *cmd, char *resp, unsigned resp_cap, unsigned timeout_ms)
{
    lk_u64 tok = pearl_modem_at_submit(cmd, timeout_ms);
    if (!tok) return -1;
    uint32_t start = md_now_ms();
    for (;;) {
        int res = -1;
        int got = pearl_modem_at_take(tok, resp, resp_cap, &res);
        if (got == 1) return res;
        if (got < 0) return -1;
        if (md_now_ms() - start > timeout_ms + 500U) {
            pearl_modem_at_cancel(tok);
            return -2;
        }
        md_sleep_ms(5U);
    }
}

lk_u64 pearl_modem_mipc_submit(const unsigned char *frame, lk_u32 len)
{
    if (!frame || len < 16U || len > MD_MIPC_FRAME_MAX) return 0;
    uint64_t tok = 0;
    lck_mtx_lock(&g_mipc_lock);
    if (g_mipc_online) {
        for (unsigned i = 0; i < MD_MIPC_SLOTS; ++i) {
            if (!g_mipc_slots[i].state) {
                uint16_t txid = g_mipc_next_txid++;
                if (!txid) txid = g_mipc_next_txid++;
                tok = ++g_mipc_next_tok;
                if (!tok) tok = ++g_mipc_next_tok;
                g_mipc_slots[i].token = tok;
                g_mipc_slots[i].txid  = txid;
                g_mipc_slots[i].len   = len;
                memcpy(g_mipc_slots[i].buf, frame, len);
                g_mipc_slots[i].buf[12] = (unsigned char)(txid & 0xFFU);
                g_mipc_slots[i].buf[13] = (unsigned char)(txid >> 8);
                g_mipc_slots[i].state   = 1U;
                break;
            }
        }
    }
    lck_mtx_unlock(&g_mipc_lock);
    return tok;
}

int pearl_modem_mipc_take(lk_u64 token, unsigned char *frame, lk_u32 cap, lk_u32 *len)
{
    if (!token || !frame || !len) return -1;
    int found = -1;
    lck_mtx_lock(&g_mipc_lock);
    for (unsigned i = 0; i < MD_MIPC_SLOTS; ++i) {
        if (g_mipc_slots[i].state && g_mipc_slots[i].token == token) {
            found = 0;
            if (g_mipc_slots[i].state == 3U) {
                uint32_t n = g_mipc_slots[i].len < cap ? g_mipc_slots[i].len : cap;
                memcpy(frame, g_mipc_slots[i].buf, n);
                *len = n;
                g_mipc_slots[i].state = 0;
                found = 1;
            }
            break;
        }
    }
    lck_mtx_unlock(&g_mipc_lock);
    return found;
}

int pearl_modem_mipc_pop_event(unsigned char *frame, lk_u32 cap, lk_u32 *len)
{
    int got = 0;
    lck_mtx_lock(&g_mipc_lock);
    if (g_mipc_ev_tail != g_mipc_ev_head) {
        uint32_t n = g_mipc_ev_len[g_mipc_ev_tail];
        if (n > cap) n = cap;
        memcpy(frame, g_mipc_ev_buf[g_mipc_ev_tail], n);
        *len = n;
        g_mipc_ev_tail = (g_mipc_ev_tail + 1U) % MD_MIPC_EV_MAX;
        got = 1;
    }
    lck_mtx_unlock(&g_mipc_lock);
    return got;
}

/* ---- Interactive PEARL> shell ("modem status|start|at|dpmaif|ping|ee") ---- */

static int parse_ipv4(const char *s, unsigned char ip[4])
{
    for (unsigned i = 0; i < 4U; ++i) {
        unsigned v = 0, d = 0;
        while (*s >= '0' && *s <= '9') { v = v * 10U + (unsigned)(*s++ - '0'); ++d; }
        if (!d || v > 255U) return -1;
        ip[i] = (unsigned char)v;
        if (i < 3U) {
            if (*s != '.') return -1;
            ++s;
        }
    }
    return 0;
}

static uint16_t inet_cksum(const unsigned char *buf, unsigned len)
{
    uint32_t sum = 0;
    for (unsigned i = 0; i + 1U < len; i += 2U)
        sum += ((uint32_t)buf[i] << 8) | buf[i + 1U];
    if (len & 1U) sum += (uint32_t)buf[len - 1U] << 8;
    while (sum >> 16) sum = (sum & 0xFFFFU) + (sum >> 16);
    return (uint16_t)(~sum & 0xFFFFU);
}

static void md_print_ring(const char *name,
                          const volatile struct md_ring_snapshot *source,
                          void (*out_fn)(const char *))
{
    struct md_ring_snapshot s = *source;
    int free_bytes = -1;
    if (s.tx_len && s.tx_rd < s.tx_len && s.tx_wr < s.tx_len) {
        uint32_t used = s.tx_wr >= s.tx_rd ? s.tx_wr - s.tx_rd :
                        s.tx_wr + s.tx_len - s.tx_rd;
        free_bytes = (int)(s.tx_len - used);
    }
    char buf[256];
    snprintf(buf, sizeof(buf),
             "modem %s sample=%u rx=%u/%u/%u tx=%u/%u/%u free=%d\n",
             name, s.sample_ms, s.rx_rd, s.rx_wr, s.rx_len,
             s.tx_rd, s.tx_wr, s.tx_len, free_bytes);
    out_fn(buf);
}

static void md_print_diag(void (*out_fn)(const char *))
{
    char buf[512];
    uint32_t now = md_now_ms();
    snprintf(buf, sizeof(buf),
             "modem diag loops=%u age=%u phase=%u q=%u running=%d "
             "sample_age=%u busy=%08x rch=%08x\n",
             g_md_diag.loops, (unsigned)(now - g_md_diag.loop_ms),
             g_md_diag.phase, g_md_diag.queue, g_md.owner_running,
             (unsigned)(now - g_md_diag.sample_ms), g_md_diag.busy, g_md_diag.rch);
    out_fn(buf);
    md_print_ring("q5", &g_md_diag.q5, out_fn);
    snprintf(buf, sizeof(buf),
             "modem tx at=%u q=%u ch=%u seq=%u len=%u rc=%d ringerr=%u "
             "pending=%u pending_ch=%u pending_busy=%08x\n",
             g_md_diag.tx_ms, g_md_diag.tx_q, g_md_diag.tx_ch,
             g_md_diag.tx_seq, g_md_diag.tx_len, g_md_diag.tx_rc,
             g_md_diag.tx_ring_errors, g_md_diag.doorbell_pending,
             g_md_diag.doorbell_ch, g_md_diag.doorbell_busy);
    out_fn(buf);
    snprintf(buf, sizeof(buf),
             "modem rx at=%u ch=%u seq=%u len=%u errors=%u first=%d q=%u at=%u\n",
             g_md_diag.last_rx_ms, g_md_diag.last_rx_ch,
             g_md_diag.last_rx_seq, g_md_diag.last_rx_len, g_md_diag.rx_errors,
             g_md_diag.first_rx_error, g_md_diag.first_rx_error_q,
             g_md_diag.first_rx_error_ms);
    out_fn(buf);
    if (g_md_diag.rx_errors) md_print_ring("rxerr", &g_md_diag.first_rx_ring, out_fn);
    snprintf(buf, sizeof(buf),
             "modem atdiag active=%d acc=%u final=%d timeouts=%u first=%u "
             "busy=%08x rch=%08x\n",
             g_at_active, g_at_acc_len, g_at_done_code, g_md_diag.at_timeouts,
             g_md_diag.first_at_timeout_ms, g_md_diag.first_at_busy,
             g_md_diag.first_at_rch);
    out_fn(buf);
    if (g_md_diag.at_timeouts) md_print_ring("attimeout", &g_md_diag.first_at_q5, out_fn);
    out_fn("modem diag end\n");
}

void pearl_modem_shell(const char *args, void (*out_fn)(const char *))
{
    if (!out_fn) return;
    while (args && *args == ' ') ++args;
    char buf[512];

    if (!args || !*args || !strcmp(args, "status")) {
        snprintf(buf, sizeof(buf),
                 "modem cfg=%d started=%d state=%d at=%d mipc=%d tags=%u "
                 "rx=%u tx=%u rpc=%u fs=%u sys=%u ee=%x '%s'\n",
                 g_md.have_cfg, g_md.started, g_md.state, g_at_online, g_mipc_online,
                 g_md.plan.tag_count, g_md.rx_pkts, g_md.tx_pkts, g_md.rpc_cnt,
                 g_md.fs_cnt, g_md.sys_cnt, g_md.ee_bits, g_md.ee_summary);
        out_fn(buf);
        pearl_dpmaif_stats(buf, sizeof(buf));
        out_fn(buf);
        return;
    }
    if (!strcmp(args, "diag")) {
        md_print_diag(out_fn);
        return;
    }
    if (!strcmp(args, "fstrace")) {
        if (g_md.started) {
            out_fn("ERR enable fstrace before modem start\n");
        } else {
            g_md.fs_trace = 1;
            out_fn("OK fstrace\n");
        }
        return;
    }
    if (!strcmp(args, "trace")) {
        /* Console-independent progress: works even while the owner thread is
         * stalled inside an MMIO window with the console lock held. */
        uint32_t now = md_now_ms();
        snprintf(buf, sizeof(buf),
                 "modem trace stage=%u sub=%u at=%ums done=%d err=%d state=%d stopat=%u\n",
                 g_md.stage, g_md.stage_sub,
                 (unsigned)(now - g_md.stage_ms),
                 g_md.owner_done, g_md.owner_err, g_md.state, g_md.stop_at);
        out_fn(buf);
        return;
    }
    if (!strncmp(args, "stopat ", 7)) {
        /* Bisect a wedging stage without reflashing: the owner aborts just
         * before the given stage id, so the kernel stays alive and `trace`
         * still answers. stopat=0 clears the limit. Each change also clears
         * the previous run's registers so `trace` reads as a fresh attempt. */
        uint32_t v = 0;
        const char *p = args + 7;
        while (*p == ' ') ++p;
        while (*p >= '0' && *p <= '9') { v = v * 10U + (uint32_t)(*p - '0'); ++p; }
        g_md.stop_at = v;
        if (!g_md.owner_running) {
            g_md.stage = 0; g_md.stage_sub = 0; g_md.stage_ms = md_now_ms();
            g_md.owner_done = 0; g_md.owner_err = 0;
        }
        snprintf(buf, sizeof(buf), "stopat=%u running=%d\n", g_md.stop_at, g_md.owner_running);
        out_fn(buf);
        return;
    }
    if (!strcmp(args, "start")) {
        int rc = pearl_modem_start();
        snprintf(buf, sizeof(buf), rc ? "ERR %d\n" : "OK started\n", rc);
        out_fn(buf);
        return;
    }
    if (!strcmp(args, "dpmaif")) {
        pearl_dpmaif_stats(buf, sizeof(buf));
        out_fn(buf);
        return;
    }
    if (!strcmp(args, "ee")) {
        md_decode_ee("SHELL");
        snprintf(buf, sizeof(buf), "ee=%x summary='%s'\n", g_md.ee_bits, g_md.ee_summary);
        out_fn(buf);
        return;
    }
    if (!strncmp(args, "at ", 3)) {
        const char *cmd = args + 3;
        while (*cmd == ' ') ++cmd;
        char rsp[1024];
        rsp[0] = 0;
        int rc = pearl_modem_at_exec(cmd, rsp, sizeof(rsp), 8000U);
        snprintf(buf, sizeof(buf), "AT rc=%d\n", rc);
        out_fn(buf);
        if (rsp[0]) out_fn(rsp);
        out_fn("\n");
        return;
    }
    if (!strncmp(args, "ping ", 5)) {
        /* Usage: modem ping <dst_ipv4> <src_ipv4> */
        const char *p = args + 5;
        while (*p == ' ') ++p;
        const char *sp = strchr(p, ' ');
        if (!sp) { out_fn("usage: modem ping <dst_ip> <src_ip>\n"); return; }
        unsigned char dst[4], src[4];
        if (parse_ipv4(p, dst) || parse_ipv4(sp + 1, src)) {
            out_fn("ERR invalid ipv4\n");
            return;
        }
        unsigned char pkt[48];
        bzero(pkt, sizeof(pkt));
        pkt[0] = 0x45U; pkt[3] = sizeof(pkt);
        pkt[4] = 0x12U; pkt[5] = 0x34U;
        pkt[8] = 64U;   pkt[9] = 1U; /* ICMP */
        memcpy(pkt + 12U, src, 4U);
        memcpy(pkt + 16U, dst, 4U);
        uint16_t ipcs = inet_cksum(pkt, 20U);
        pkt[10] = (unsigned char)(ipcs >> 8);
        pkt[11] = (unsigned char)(ipcs & 0xFFU);
        static uint16_t seq = 1U;
        uint16_t cur_seq = seq++;
        pkt[20] = 8U; /* ICMP Echo Request */
        pkt[24] = 0x50U; pkt[25] = 0x52U; /* id = "PR" */
        pkt[26] = (unsigned char)(cur_seq >> 8);
        pkt[27] = (unsigned char)(cur_seq & 0xFFU);
        uint16_t iccs = inet_cksum(pkt + 20U, sizeof(pkt) - 20U);
        pkt[22] = (unsigned char)(iccs >> 8);
        pkt[23] = (unsigned char)(iccs & 0xFFU);

        g_ping_id = 0x5052U;
        g_ping_seq = cur_seq;
        g_ping_got_len = 0;
        g_ping_wait = 1;
        int rc = pearl_dpmaif_tx(0U, pkt, sizeof(pkt));
        if (rc) {
            g_ping_wait = 0;
            snprintf(buf, sizeof(buf), "ERR dpmaif_tx=%d\n", rc);
            out_fn(buf);
            return;
        }
        uint32_t t0 = md_now_ms();
        while (g_ping_wait && (md_now_ms() - t0 < 5000U))
            md_sleep_ms(5U);
        uint32_t rtt = md_now_ms() - t0;
        if (!g_ping_wait && g_ping_got_len >= 28U) {
            snprintf(buf, sizeof(buf), "PING OK seq=%u bytes=%u rtt=%ums from %u.%u.%u.%u\n",
                     cur_seq, (unsigned)g_ping_got_len, rtt,
                     g_ping_rx_head[12], g_ping_rx_head[13],
                     g_ping_rx_head[14], g_ping_rx_head[15]);
        } else {
            g_ping_wait = 0;
            snprintf(buf, sizeof(buf), "PING TIMEOUT seq=%u (%ums)\n", cur_seq, rtt);
        }
        out_fn(buf);
        return;
    }
    out_fn("modem commands: status | diag | start | at <cmd> | dpmaif | ping <dst> <src> | ee\n");
}
