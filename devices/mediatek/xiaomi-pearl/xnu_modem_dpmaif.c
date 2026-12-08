/* SPDX-License-Identifier: MIT
 *
 * MT6895 DPMAIF v3 (cap=0x4, single RX queue, normal+FRG BAT, PIT, 4 TX queues)
 * native data-plane driver for Pearl-XNU.
 *
 * Uses kmem_alloc_contig() + pmap_find_phys() + explicit ARM64 PoC cache
 * maintenance so zero ml_io_map VA space is consumed for DMA rings/buffers.
 */
#include <libkern/libkern.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <vm/vm_kern.h>
#include <vm/pmap.h>
#include <mach/vm_param.h>
#include <lk/pearl_modem.h>
#include <lk/pearl_modem_proto.h>

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern ppnum_t pmap_find_phys(pmap_t, addr64_t);

/* ---- MT6895 infracfg_ao DPMAIF gates/ctrl ---- */
#define DPMA_INFRA_PHYS       0x10001000UL
#define DPMA_INFRA_CG2_CLR    0x00A8U  /* bit 3: cldma_bclk / dpmaif_blk */
#define DPMA_INFRA_CG3_CLR    0x00C4U  /* bit 26: dpmaif_main */
#define DPMA_INFRA_CG4_CLR    0x00E4U  /* bit 17: dpmaif_26m */
#define DPMA_INFRA_208        0x0208U  /* bit 15: enable before DPMAIF start */
#define DPMA_INFRA_CTRL_C00   0x0C00U  /* bits [13:12] IP_BUSY_MASK */

/* ---- DPMAIF v3 register offsets (relative to each mapped 4 KiB window) ---- */
/* AO window (0x10014000): AO_UL at +0x000, AO_DL at +0x400 */
#define AO_UL_INIT_SET        0x0000U
#define AO_UL_CHNL_ARB0       0x001CU
#define AO_UL_AP_L2TIMR0      0x0080U
#define AO_UL_AP_L2TIMCR0     0x0084U
#define AO_UL_AP_L2TIMSR0     0x0088U
#define AO_UL_AP_L1TIMR0      0x008CU
#define AO_UL_APDL_L2TIMR0    0x0090U
#define AO_UL_APDL_L2TIMCR0   0x0094U
#define AO_UL_APDL_L2TIMSR0   0x0098U
#define AO_UL_IP_BUSY_MASK    0x009CU
#define AO_DL_INIT_SET        0x0400U

/* PD window (0x1022D000): UL +0x000, DL +0x100, MISC +0x400,
 *                         SRAM_DL +0xC00, SRAM_UL +0xD00, SRAM_MISC +0xE00 */
#define PD_UL_DBG_STA2        0x0088U
#define PD_UL_ADD_DESC_CH(q)  (0x00B0U + (q) * 4U)

#define PD_DL_BAT_INIT        0x0100U
#define PD_DL_BAT_ADD         0x0104U
#define PD_DL_BAT_INIT_CON0   0x0108U
#define PD_DL_BAT_INIT_CON1   0x010CU
#define PD_DL_PIT_INIT        0x0120U
#define PD_DL_PIT_ADD         0x0124U
#define PD_DL_PIT_INIT_CON0   0x0128U
#define PD_DL_PIT_INIT_CON1   0x012CU
#define PD_DL_PIT_INIT_CON3   0x0134U
#define PD_DL_RESERVE_RW      0x01A8U
#define PD_DL_DBG_STA1        0x01B4U

#define PD_MISC_AP_L2TISAR0   0x0400U
#define PD_MISC_APDL_L2TISAR0 0x0450U
#define PD_MISC_AP_IP_BUSY    0x0460U
#define PD_MISC_CG_EN         0x0468U
#define PD_MISC_OVERWRITE_CFG 0x0490U
#define PD_MISC_MEM_CLR       0x0494U

#define SRAM_DL_PKTINFO_CON0  0x0C00U
#define SRAM_DL_PKTINFO_CON1  0x0C04U
#define SRAM_DL_PKTINFO_CON2  0x0C08U
#define SRAM_DL_RDY_CHK_THRES 0x0C0CU
#define SRAM_DL_RDY_FRG_THRES 0x0C10U
#define SRAM_DL_PIT_STA3      0x0C60U
#define SRAM_DL_FRGBAT_STA2   0x0C78U
#define SRAM_DL_BAT_STA2      0x0CD8U

#define SRAM_UL_CHNL_CON0(q)  (0x0D10U + (q) * 0x10U)
#define SRAM_UL_CHNL_CON1(q)  (0x0D14U + (q) * 0x10U)
#define SRAM_UL_CH_STA(q)     (0x0D70U + (q) * 4U)

#define SRAM_MISC_REMAP(i)    (0x0E0CU + (i) * 4U)

/* ---- Ring sizing (well above MT6895 thresholds 62/64/124, compact contiguous DMA) ---- */
#define DPMA_TXQ_NUM          4U
#define DPMA_DRB_CNT          1024U   /* 1024 * 8B = 8 KiB per TXQ */
#define DPMA_BAT_CNT          1024U   /* 1024 * 8B = 8 KiB ring + 2 MiB buffer slab */
#define DPMA_FRG_CNT          1024U   /* 1024 * 8B = 8 KiB ring + 2 MiB buffer slab */
#define DPMA_PIT_CNT          2048U   /* 2048 * 16B = 32 KiB ring */
#define DPMA_BUF_STRIDE       2048U
#define DPMA_BAT_HW_SZ        1664U   /* 128 * 13 */
#define DPMA_FRG_HW_SZ        1920U   /* 128 * 15 */
#define DPMA_TX_SLOTS         256U    /* 256 * 2048B = 512 KiB TX payload slab */

struct dpma_dma_buf {
    vm_offset_t va;
    uint64_t    pa;
    vm_size_t   size;
};

struct dpma_drb {
    uint32_t w0;
    uint32_t w1;
};

struct dpma_bat {
    uint32_t addr_lo;
    uint32_t addr_hi;
};

struct dpma_pit {
    uint32_t w0;
    uint32_t w1;
    uint32_t w2;
    uint32_t w3;
};

static struct {
    int ready;
    int failed;
    vm_offset_t infra;
    vm_offset_t ao;
    vm_offset_t pd;

    struct dpma_dma_buf drb[DPMA_TXQ_NUM];
    struct dpma_dma_buf tx_pool;
    struct dpma_dma_buf bat_ring;
    struct dpma_dma_buf bat_bufs;
    struct dpma_dma_buf frg_ring;
    struct dpma_dma_buf frg_bufs;
    struct dpma_dma_buf pit_ring;

    uint32_t drb_wr[DPMA_TXQ_NUM];
    uint32_t drb_rd[DPMA_TXQ_NUM];
    uint32_t tx_slot_cur;
    uint32_t pit_rd;
    uint32_t bat_wr;
    uint32_t frg_wr;

    /* Reassembly state across MSG + PD PIT entries */
    int      rx_in_pkt;
    uint32_t rx_chan;
    uint32_t rx_drop;
    uint32_t rx_len;
    unsigned char rx_pkt[4096];

    uint64_t tx_pkts;
    uint64_t tx_bytes;
    uint64_t tx_drops;
    uint64_t rx_pkts;
    uint64_t rx_bytes;
    uint64_t rx_drops;

    pearl_dpmaif_rx_fn rx_cb;
} g_dpma;

static LCK_GRP_DECLARE(g_dpma_grp, "pearl-dpmaif");
static LCK_MTX_DECLARE(g_dpma_lock, &g_dpma_grp);

static inline uint32_t dp_rd(vm_offset_t base, uint32_t off)
{
    uint32_t v = *(volatile uint32_t *)(base + off);
    __asm__ volatile("dsb sy" ::: "memory");
    return v;
}

static inline void dp_wr(vm_offset_t base, uint32_t off, uint32_t v)
{
    *(volatile uint32_t *)(base + off) = v;
    __asm__ volatile("dsb sy" ::: "memory");
}

static void dp_cache_clean(const void *ptr, size_t len)
{
    uintptr_t a = (uintptr_t)ptr & ~63UL;
    uintptr_t end = (uintptr_t)ptr + len;
    for (; a < end; a += 64UL)
        __asm__ volatile("dc cvac, %0" :: "r"(a) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

static void dp_cache_inv(const void *ptr, size_t len)
{
    uintptr_t a = (uintptr_t)ptr & ~63UL;
    uintptr_t end = (uintptr_t)ptr + len;
    for (; a < end; a += 64UL)
        __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

static int dp_alloc_dma(struct dpma_dma_buf *b, vm_size_t size)
{
    vm_size_t aligned = (size + PAGE_MASK) & ~(vm_size_t)PAGE_MASK;
    vm_offset_t va = 0;
    kern_return_t kr = kmem_alloc_contig(kernel_map, &va, aligned, PAGE_MASK,
                                         0, 0, KMA_DATA | KMA_ZERO | KMA_PERMANENT,
                                         VM_KERN_MEMORY_IOKIT);
    if (kr != KERN_SUCCESS || !va) return -1;
    ppnum_t pn = pmap_find_phys(kernel_pmap, (addr64_t)va);
    if (!pn) return -2;
    uint64_t pa = ((uint64_t)pn) << PAGE_SHIFT;
    if (pa >= (1ULL << 36)) {
        printf("YukinoXNU: DPMAIF DMA PA %llx exceeds 36-bit mask\n",
               (unsigned long long)pa);
        return -3;
    }
    b->va   = va;
    b->pa   = pa;
    b->size = aligned;
    dp_cache_clean((const void *)va, aligned);
    return 0;
}

static int dp_wait_clear(vm_offset_t base, uint32_t off, uint32_t mask, unsigned loops)
{
    for (unsigned i = 0; i < loops; ++i) {
        if ((dp_rd(base, off) & mask) == 0U) return 0;
        __asm__ volatile("yield" ::: "memory");
    }
    return -1;
}

static int dp_dl_add_bat(uint32_t count, int is_frg)
{
    if (!count) return 0;
    uint32_t v = (count & 0xFFFFU) | (1U << 31) | (is_frg ? (1U << 16) : 0U);
    if (dp_wait_clear(g_dpma.pd, PD_DL_BAT_ADD, 1U << 31, 500000U)) return -1;
    dp_wr(g_dpma.pd, PD_DL_BAT_ADD, v);
    return 0;
}

static int dp_dl_add_pit(uint32_t count)
{
    if (!count) return 0;
    uint32_t v = (count & 0x3FFFFU) | (1U << 31);
    if (dp_wait_clear(g_dpma.pd, PD_DL_PIT_ADD, 1U << 31, 500000U)) return -1;
    dp_wr(g_dpma.pd, PD_DL_PIT_ADD, v);
    return dp_wait_clear(g_dpma.pd, PD_DL_PIT_ADD, 1U << 31, 500000U);
}

static int dp_dl_bat_init_cmd(int is_frg, uint32_t flags)
{
    uint32_t v = (1U << 31) | flags | (is_frg ? (1U << 16) : 0U);
    if (dp_wait_clear(g_dpma.pd, PD_DL_BAT_INIT, 1U << 31, 500000U)) return -1;
    dp_wr(g_dpma.pd, PD_DL_BAT_INIT, v);
    return dp_wait_clear(g_dpma.pd, PD_DL_BAT_INIT, 1U << 31, 500000U);
}

static int dp_dl_pit_init_cmd(void)
{
    uint32_t v = (1U << 31) | 1U; /* INIT_EN | ALLSET */
    if (dp_wait_clear(g_dpma.pd, PD_DL_PIT_INIT, 1U << 31, 500000U)) return -1;
    dp_wr(g_dpma.pd, PD_DL_PIT_INIT, v);
    return dp_wait_clear(g_dpma.pd, PD_DL_PIT_INIT, 1U << 31, 500000U);
}

int pearl_dpmaif_init_hw(const struct pearl_modem_config *cfg, lk_u64 md_bank0_base)
{
    lck_mtx_lock(&g_dpma_lock);
    if (g_dpma.ready) {
        lck_mtx_unlock(&g_dpma_lock);
        return 0;
    }

    uint64_t ao_pa = (cfg && cfg->dpmaif_ao_base) ? cfg->dpmaif_ao_base : 0x10014000ULL;
    uint64_t pd_pa = (cfg && cfg->dpmaif_pd_base) ? cfg->dpmaif_pd_base : 0x1022D000ULL;

    if (!g_dpma.infra) g_dpma.infra = ml_io_map(DPMA_INFRA_PHYS, 0x1000U);
    if (!g_dpma.ao)    g_dpma.ao    = ml_io_map((vm_offset_t)ao_pa, 0x1000U);
    if (!g_dpma.pd)    g_dpma.pd    = ml_io_map((vm_offset_t)pd_pa, 0x1000U);
    if (!g_dpma.infra || !g_dpma.ao || !g_dpma.pd) {
        g_dpma.failed = 1;
        lck_mtx_unlock(&g_dpma_lock);
        printf("YukinoXNU: DPMAIF MMIO map failed\n");
        return -1;
    }

    /* Allocate DMA rings & buffer slabs once. */
    if (!g_dpma.pit_ring.va) {
        for (unsigned q = 0; q < DPMA_TXQ_NUM; ++q) {
            if (dp_alloc_dma(&g_dpma.drb[q], DPMA_DRB_CNT * sizeof(struct dpma_drb)))
                goto alloc_fail;
        }
        if (dp_alloc_dma(&g_dpma.tx_pool,  DPMA_TX_SLOTS * DPMA_BUF_STRIDE) ||
            dp_alloc_dma(&g_dpma.bat_ring, DPMA_BAT_CNT * sizeof(struct dpma_bat)) ||
            dp_alloc_dma(&g_dpma.bat_bufs, DPMA_BAT_CNT * DPMA_BUF_STRIDE) ||
            dp_alloc_dma(&g_dpma.frg_ring, DPMA_FRG_CNT * sizeof(struct dpma_bat)) ||
            dp_alloc_dma(&g_dpma.frg_bufs, DPMA_FRG_CNT * DPMA_BUF_STRIDE) ||
            dp_alloc_dma(&g_dpma.pit_ring, DPMA_PIT_CNT * sizeof(struct dpma_pit)))
            goto alloc_fail;
    }

    /* Pre-populate normal BAT & FRG BAT descriptors pointing into their slabs. */
    struct dpma_bat *bat = (struct dpma_bat *)g_dpma.bat_ring.va;
    struct dpma_bat *frg = (struct dpma_bat *)g_dpma.frg_ring.va;
    for (uint32_t i = 0; i < DPMA_BAT_CNT; ++i) {
        uint64_t pa = g_dpma.bat_bufs.pa + (uint64_t)i * DPMA_BUF_STRIDE;
        bat[i].addr_lo = (uint32_t)pa;
        bat[i].addr_hi = (uint32_t)((pa >> 32) & 0xFFU);
    }
    for (uint32_t i = 0; i < DPMA_FRG_CNT; ++i) {
        uint64_t pa = g_dpma.frg_bufs.pa + (uint64_t)i * DPMA_BUF_STRIDE;
        frg[i].addr_lo = (uint32_t)pa;
        frg[i].addr_hi = (uint32_t)((pa >> 32) & 0xFFU);
    }
    dp_cache_clean((const void *)g_dpma.bat_ring.va, g_dpma.bat_ring.size);
    dp_cache_clean((const void *)g_dpma.frg_ring.va, g_dpma.frg_ring.size);
    dp_cache_inv((const void *)g_dpma.bat_bufs.va, g_dpma.bat_bufs.size);
    dp_cache_inv((const void *)g_dpma.frg_bufs.va, g_dpma.frg_bufs.size);
    dp_cache_inv((const void *)g_dpma.pit_ring.va, g_dpma.pit_ring.size);

    /* 1. Ungate the 3 DPMAIF clocks in infracfg_ao & set +0x208 BIT(15). */
    dp_wr(g_dpma.infra, DPMA_INFRA_CG2_CLR, 1U << 3);
    dp_wr(g_dpma.infra, DPMA_INFRA_CG3_CLR, 1U << 26);
    dp_wr(g_dpma.infra, DPMA_INFRA_CG4_CLR, 1U << 17);
    dp_wr(g_dpma.infra, DPMA_INFRA_208, dp_rd(g_dpma.infra, DPMA_INFRA_208) | (1U << 15));
    {
        uint32_t c = dp_rd(g_dpma.infra, DPMA_INFRA_CTRL_C00);
        c |= (3U << 12);
        c &= ~(1U << 13);
        dp_wr(g_dpma.infra, DPMA_INFRA_CTRL_C00, c);
    }
    printf("YukinoXNU: DPMAIF step=1 clocks-on done\n");

    /* 2. Common HW init: SRAM clear, disable HW CG, MD bank remap, L1 mask, sentinel. */
    dp_wr(g_dpma.pd, PD_MISC_MEM_CLR, dp_rd(g_dpma.pd, PD_MISC_MEM_CLR) | 1U);
    if (dp_wait_clear(g_dpma.pd, PD_MISC_MEM_CLR, 1U, 500000U)) {
        printf("YukinoXNU: DPMAIF MEM_CLR timeout\n");
        g_dpma.failed = 2;
        lck_mtx_unlock(&g_dpma_lock);
        return -2;
    }
    printf("YukinoXNU: DPMAIF step=2 sram-clear done\n");
    dp_wr(g_dpma.pd, PD_MISC_CG_EN, 0x7FU);
    lk_u32 remap[8];
    pmd_dpmaif_remap_words(md_bank0_base ? md_bank0_base : 0xD0000000ULL, remap);
    for (unsigned i = 0; i < 8U; ++i)
        dp_wr(g_dpma.pd, SRAM_MISC_REMAP(i), remap[i]);
    dp_wr(g_dpma.ao, AO_UL_AP_L1TIMR0, (1U << 9) | (1U << 10) | (1U << 15) | (1U << 16));
    dp_wr(g_dpma.pd, PD_DL_RESERVE_RW, 0xFFU);

    /* 3. Clear & mask L2 interrupts (we poll cleanly on the modem owner thread). */
    dp_wr(g_dpma.pd, PD_MISC_AP_L2TISAR0, 0xFFFFFFFFU);
    dp_wr(g_dpma.pd, PD_MISC_APDL_L2TISAR0, 0xFFFFFFFFU);
    dp_wr(g_dpma.pd, PD_MISC_AP_IP_BUSY, 0xFFFFFFFFU);
    dp_wr(g_dpma.ao, AO_UL_AP_L2TIMSR0, 0xFFFFFFFFU);
    dp_wr(g_dpma.ao, AO_UL_APDL_L2TIMSR0, 0xFFFFFFFFU);
    dp_wr(g_dpma.ao, AO_UL_IP_BUSY_MASK, 0U);

    /* 4. RX HW init (PIT + thresholds + performance + HW checksum). */
    /* PKTINFO_CON0: bid_maxcnt=1 [31:16], remain_minsz=64/16=4 [15:8], chk_rb_pitnum=64 [7:0] */
    dp_wr(g_dpma.pd, SRAM_DL_PKTINFO_CON0, (1U << 16) | (4U << 8) | 64U);
    dp_wr(g_dpma.pd, SRAM_DL_PKTINFO_CON1, 3080U);
    /* PKTINFO_CON2: pit_chknum=124 [31:24], bat_bufsz=1664/128=13 [16:8], bat_rsv_len=0 [7:0] */
    dp_wr(g_dpma.pd, SRAM_DL_PKTINFO_CON2, (124U << 24) | (13U << 8) | 0U);
    /* RDY_CHK_THRES: chksum_en BIT(31), pkt_align_en BIT(23) 64B (bit22=0),
     *                bat_chk_thres=62 [21:16], pit_burst_en BIT(13) */
    dp_wr(g_dpma.pd, SRAM_DL_RDY_CHK_THRES,
          (1U << 31) | (1U << 23) | (62U << 16) | (1U << 13));
    /* RDY_CHK_FRG_THRES: frg_en BIT(28), frg_bufsz=1920/128=15 [15:8], frg_chk_thres=62 [7:0] */
    dp_wr(g_dpma.pd, SRAM_DL_RDY_FRG_THRES, (1U << 28) | (15U << 8) | 62U);
    printf("YukinoXNU: DPMAIF step=3 rx-cfg done\n");

    /* PIT init */
    dp_wr(g_dpma.pd, PD_DL_PIT_INIT_CON0, (uint32_t)g_dpma.pit_ring.pa);
    dp_wr(g_dpma.pd, PD_DL_PIT_INIT_CON1,
          (uint32_t)(((g_dpma.pit_ring.pa >> 8) & 0xFF000000ULL) | (DPMA_PIT_CNT & 0x3FFFFU)));
    dp_wr(g_dpma.pd, PD_DL_PIT_INIT_CON3, 1U); /* PIT_EN */
    if (dp_dl_pit_init_cmd()) {
        printf("YukinoXNU: DPMAIF PIT init timeout\n");
        g_dpma.failed = 3;
        lck_mtx_unlock(&g_dpma_lock);
        return -3;
    }

    /* 5. Normal BAT & FRG BAT init + initial credit post. */
    dp_wr(g_dpma.pd, PD_DL_BAT_INIT_CON0, (uint32_t)g_dpma.bat_ring.pa);
    dp_wr(g_dpma.pd, PD_DL_BAT_INIT_CON1,
          (uint32_t)(((g_dpma.bat_ring.pa >> 8) & 0xFF000000ULL) | (1U << 22) | (DPMA_BAT_CNT & 0xFFFFU)));
    if (dp_dl_bat_init_cmd(0, 1U)) goto bat_fail;

    dp_wr(g_dpma.pd, PD_DL_BAT_INIT_CON0, (uint32_t)g_dpma.frg_ring.pa);
    dp_wr(g_dpma.pd, PD_DL_BAT_INIT_CON1,
          (uint32_t)(((g_dpma.frg_ring.pa >> 8) & 0xFF000000ULL) | (1U << 22) | (DPMA_FRG_CNT & 0xFFFFU)));
    if (dp_dl_bat_init_cmd(1, 1U)) goto bat_fail;

    if (dp_dl_add_bat(DPMA_BAT_CNT - 1U, 0) || dp_dl_add_bat(DPMA_FRG_CNT - 1U, 1))
        goto bat_fail;
    g_dpma.bat_wr = DPMA_BAT_CNT - 1U;
    g_dpma.frg_wr = DPMA_FRG_CNT - 1U;

    /* Enable both normal BAT and FRG BAT queues (ONLY_ENABLE_BIT=0 + BAT_EN=BIT(16)). */
    dp_wr(g_dpma.pd, PD_DL_BAT_INIT_CON1, dp_rd(g_dpma.pd, PD_DL_BAT_INIT_CON1) | (1U << 16));
    if (dp_dl_bat_init_cmd(0, 0U)) goto bat_fail;
    dp_wr(g_dpma.pd, PD_DL_BAT_INIT_CON1, dp_rd(g_dpma.pd, PD_DL_BAT_INIT_CON1) | (1U << 16));
    if (dp_dl_bat_init_cmd(1, 0U)) goto bat_fail;
    printf("YukinoXNU: DPMAIF step=5 bat-init done\n");

    /* 6. TX HW init (4 queues). */
    uint32_t arb = 0;
    for (unsigned q = 0; q < DPMA_TXQ_NUM; ++q) {
        uint64_t pa = g_dpma.drb[q].pa;
        /* Size field is in 4-byte words = DPMA_DRB_CNT * 2. */
        dp_wr(g_dpma.pd, SRAM_UL_CHNL_CON0(q), (uint32_t)pa);
        dp_wr(g_dpma.pd, SRAM_UL_CHNL_CON1(q),
              (uint32_t)(((pa >> 8) & 0xFF000000ULL) | ((DPMA_DRB_CNT * 2U) & 0xFFFFU)));
        arb |= (1U << q) | (1U << (8U + q)); /* rdy_en + arb_en */
        g_dpma.drb_wr[q] = 0;
        g_dpma.drb_rd[q] = 0;
    }
    dp_wr(g_dpma.ao, AO_UL_CHNL_ARB0, arb);
    printf("YukinoXNU: DPMAIF step=6 tx-cfg done\n");

    /* 7. Sync SRAM shadow & assert UL/DL init done. */
    dp_wr(g_dpma.pd, PD_MISC_OVERWRITE_CFG, dp_rd(g_dpma.pd, PD_MISC_OVERWRITE_CFG) | 1U);
    if (dp_wait_clear(g_dpma.pd, PD_MISC_OVERWRITE_CFG, 1U, 500000U)) {
        printf("YukinoXNU: DPMAIF OVERWRITE_CFG timeout\n");
        g_dpma.failed = 5;
        lck_mtx_unlock(&g_dpma_lock);
        return -5;
    }
    dp_wr(g_dpma.ao, AO_UL_INIT_SET, 1U);
    dp_wr(g_dpma.ao, AO_DL_INIT_SET, 1U);
    dp_wr(g_dpma.pd, PD_MISC_AP_IP_BUSY, 0xFFFFFFFFU);

    g_dpma.pit_rd    = 0;
    g_dpma.rx_in_pkt = 0;
    g_dpma.ready     = 1;
    g_dpma.failed    = 0;
    printf("YukinoXNU: DPMAIF v3 ready pit=%llx(%u) bat=%llx(%u) frg=%llx(%u) drb0=%llx(%u) bank0=%llx\n",
           (unsigned long long)g_dpma.pit_ring.pa, DPMA_PIT_CNT,
           (unsigned long long)g_dpma.bat_ring.pa, DPMA_BAT_CNT,
           (unsigned long long)g_dpma.frg_ring.pa, DPMA_FRG_CNT,
           (unsigned long long)g_dpma.drb[0].pa, DPMA_DRB_CNT,
           (unsigned long long)md_bank0_base);
    lck_mtx_unlock(&g_dpma_lock);
    return 0;

bat_fail:
    printf("YukinoXNU: DPMAIF BAT init timeout\n");
    g_dpma.failed = 4;
    lck_mtx_unlock(&g_dpma_lock);
    return -4;

alloc_fail:
    printf("YukinoXNU: DPMAIF contiguous DMA allocation failed\n");
    g_dpma.failed = 6;
    lck_mtx_unlock(&g_dpma_lock);
    return -6;
}

int pearl_dpmaif_tx(unsigned channel_id, const unsigned char *ip, unsigned length)
{
    if (!ip || !length || length > DPMA_BUF_STRIDE) return -1;
    lck_mtx_lock(&g_dpma_lock);
    if (!g_dpma.ready) {
        lck_mtx_unlock(&g_dpma_lock);
        return -2;
    }

    const unsigned q = 0U;
    uint32_t hw_rd = (dp_rd(g_dpma.pd, SRAM_UL_CH_STA(q)) >> 16) / 2U;
    if (hw_rd < DPMA_DRB_CNT) g_dpma.drb_rd[q] = hw_rd;

    uint32_t wr = g_dpma.drb_wr[q];
    uint32_t used = (wr >= g_dpma.drb_rd[q]) ?
                    (wr - g_dpma.drb_rd[q]) :
                    (DPMA_DRB_CNT - g_dpma.drb_rd[q] + wr);
    if (used + 4U >= DPMA_DRB_CNT) {
        g_dpma.tx_drops++;
        lck_mtx_unlock(&g_dpma_lock);
        return -3;
    }

    /* Copy IP packet into contiguous TX DMA slot and clean PoC. */
    uint32_t slot = g_dpma.tx_slot_cur++ % DPMA_TX_SLOTS;
    unsigned char *dst = (unsigned char *)g_dpma.tx_pool.va + (size_t)slot * DPMA_BUF_STRIDE;
    uint64_t dst_pa = g_dpma.tx_pool.pa + (uint64_t)slot * DPMA_BUF_STRIDE;
    memcpy(dst, ip, length);
    dp_cache_clean(dst, length);

    /* Write MSG DRB + PD DRB (2 entries = 4 32-bit words). */
    struct dpma_drb *ring = (struct dpma_drb *)g_dpma.drb[q].va;
    uint32_t i0 = wr;
    uint32_t i1 = (wr + 1U) % DPMA_DRB_CNT;

    /* MSG DRB: dtyp=1 [1:0], c_bit=1 [2], packet_len [31:16];
     *          w1: count_l=0 [15:0], channel_id [23:16], ipv4/l4=0 */
    ring[i0].w0 = 1U | (1U << 2) | ((length & 0xFFFFU) << 16);
    ring[i0].w1 = (channel_id & 0xFFU) << 16;

    /* PD DRB: dtyp=0 [1:0], c_bit=0 [2], addr_ext [15:8], data_len [31:16];
     *         w1: addr_lo [31:0] */
    ring[i1].w0 = ((uint32_t)((dst_pa >> 32) & 0xFFU) << 8) | ((length & 0xFFFFU) << 16);
    ring[i1].w1 = (uint32_t)dst_pa;

    dp_cache_clean(&ring[i0], sizeof(ring[i0]));
    dp_cache_clean(&ring[i1], sizeof(ring[i1]));

    g_dpma.drb_wr[q] = (wr + 2U) % DPMA_DRB_CNT;

    /* Ring hardware doorbell (2 DRBs = 4 words). */
    if (dp_wait_clear(g_dpma.pd, PD_UL_ADD_DESC_CH(q), 1U << 31, 100000U)) {
        g_dpma.tx_drops++;
        lck_mtx_unlock(&g_dpma_lock);
        return -4;
    }
    dp_wr(g_dpma.pd, PD_UL_ADD_DESC_CH(q), (1U << 31) | 4U);

    g_dpma.tx_pkts++;
    g_dpma.tx_bytes += length;
    lck_mtx_unlock(&g_dpma_lock);
    return 0;
}

void pearl_dpmaif_poll(void)
{
    pearl_dpmaif_rx_fn cb = NULL;
    unsigned char deliver[4096];
    unsigned deliver_len = 0, deliver_chan = 0, deliver_ver = 0;

    for (unsigned budget = 0; budget < 64U; ++budget) {
        deliver_len = 0;
        lck_mtx_lock(&g_dpma_lock);
        if (!g_dpma.ready) {
            lck_mtx_unlock(&g_dpma_lock);
            return;
        }

        /* Clear any latched status bits (W1C) to keep HW busy line quiet. */
        uint32_t dl_isr = dp_rd(g_dpma.pd, PD_MISC_APDL_L2TISAR0);
        if (dl_isr) dp_wr(g_dpma.pd, PD_MISC_APDL_L2TISAR0, dl_isr);
        uint32_t ul_isr = dp_rd(g_dpma.pd, PD_MISC_AP_L2TISAR0);
        if (ul_isr) dp_wr(g_dpma.pd, PD_MISC_AP_L2TISAR0, ul_isr);

        uint32_t pit_wr = dp_rd(g_dpma.pd, SRAM_DL_PIT_STA3) & 0x3FFFFU;
        if (pit_wr >= DPMA_PIT_CNT || pit_wr == g_dpma.pit_rd) {
            lck_mtx_unlock(&g_dpma_lock);
            return;
        }

        struct dpma_pit *pit_ring = (struct dpma_pit *)g_dpma.pit_ring.va;
        uint32_t consumed_pit = 0;
        uint32_t refill_bat = 0, refill_frg = 0;

        while (g_dpma.pit_rd != pit_wr && consumed_pit < 32U) {
            struct dpma_pit *p = &pit_ring[g_dpma.pit_rd];
            dp_cache_inv(p, sizeof(*p));
            uint32_t w0 = p->w0;
            uint32_t w1 = p->w1;
            uint32_t w3 = p->w3;
            uint32_t ptype = w0 & 1U;
            uint32_t c_bit = (w0 >> 1) & 1U;

            g_dpma.pit_rd = (g_dpma.pit_rd + 1U) % DPMA_PIT_CNT;
            consumed_pit++;

            if (ptype == 1U) {
                /* DES_PT_MSG: channel_id = w0[23:16], dp = w0[31] */
                g_dpma.rx_in_pkt = 1;
                g_dpma.rx_chan   = (w0 >> 16) & 0xFFU;
                g_dpma.rx_drop   = (w0 >> 31) & 1U;
                g_dpma.rx_len    = 0;
                (void)w1;
            } else {
                /* DES_PT_PD: buf_type=w0[2], bid_lo=w0[15:3], data_len=w0[31:16],
                 *            h_bid=w3[10:8], hdr_off=w3[23:19] */
                uint32_t btype = (w0 >> 2) & 1U;
                uint32_t bid   = ((w0 >> 3) & 0x1FFFU) | (((w3 >> 8) & 0x7U) << 13);
                uint32_t dlen  = (w0 >> 16) & 0xFFFFU;

                if (btype == 0U && bid < DPMA_BAT_CNT) {
                    const unsigned char *src = (const unsigned char *)g_dpma.bat_bufs.va +
                                               (size_t)bid * DPMA_BUF_STRIDE;
                    dp_cache_inv(src, dlen < DPMA_BUF_STRIDE ? dlen : DPMA_BUF_STRIDE);
                    if (g_dpma.rx_in_pkt && !g_dpma.rx_drop &&
                        g_dpma.rx_len + dlen <= sizeof(g_dpma.rx_pkt)) {
                        memcpy(g_dpma.rx_pkt + g_dpma.rx_len, src, dlen);
                        g_dpma.rx_len += dlen;
                    } else {
                        g_dpma.rx_drop = 1;
                    }
                    refill_bat++;
                } else if (btype == 1U && bid < DPMA_FRG_CNT) {
                    const unsigned char *src = (const unsigned char *)g_dpma.frg_bufs.va +
                                               (size_t)bid * DPMA_BUF_STRIDE;
                    dp_cache_inv(src, dlen < DPMA_BUF_STRIDE ? dlen : DPMA_BUF_STRIDE);
                    if (g_dpma.rx_in_pkt && !g_dpma.rx_drop &&
                        g_dpma.rx_len + dlen <= sizeof(g_dpma.rx_pkt)) {
                        memcpy(g_dpma.rx_pkt + g_dpma.rx_len, src, dlen);
                        g_dpma.rx_len += dlen;
                    } else {
                        g_dpma.rx_drop = 1;
                    }
                    refill_frg++;
                }

                if (c_bit == 0U) {
                    if (g_dpma.rx_in_pkt && !g_dpma.rx_drop && g_dpma.rx_len >= 20U) {
                        uint8_t ver = g_dpma.rx_pkt[0] >> 4;
                        if (ver == 4U || ver == 6U) {
                            memcpy(deliver, g_dpma.rx_pkt, g_dpma.rx_len);
                            deliver_len  = g_dpma.rx_len;
                            deliver_chan = g_dpma.rx_chan;
                            deliver_ver  = ver;
                            cb = g_dpma.rx_cb;
                            g_dpma.rx_pkts++;
                            g_dpma.rx_bytes += deliver_len;
                        } else {
                            g_dpma.rx_drops++;
                        }
                    } else {
                        g_dpma.rx_drops++;
                    }
                    g_dpma.rx_in_pkt = 0;
                    g_dpma.rx_len    = 0;
                    if (deliver_len) break;
                }
            }
        }

        if (refill_bat) dp_dl_add_bat(refill_bat, 0);
        if (refill_frg) dp_dl_add_bat(refill_frg, 1);
        if (consumed_pit) dp_dl_add_pit(consumed_pit);
        lck_mtx_unlock(&g_dpma_lock);

        if (deliver_len && cb)
            cb(deliver_chan, deliver, deliver_len, deliver_ver);
        if (!consumed_pit)
            break;
    }
}

void pearl_dpmaif_set_rx(pearl_dpmaif_rx_fn cb)
{
    lck_mtx_lock(&g_dpma_lock);
    g_dpma.rx_cb = cb;
    lck_mtx_unlock(&g_dpma_lock);
}

void pearl_dpmaif_stats(char *out, unsigned cap)
{
    if (!out || !cap) return;
    /* Never block a debug/shell reader on an owner-path lock: if init is stuck
     * in MD-domain MMIO the shell must still answer instead of hanging. */
    if (!lck_mtx_try_lock(&g_dpma_lock)) {
        snprintf(out, cap, "dpmaif busy (init or IO in progress)\n");
        return;
    }
    if (!g_dpma.ready) {
        snprintf(out, cap, "dpmaif ready=0 failed=%d\n", g_dpma.failed);
        lck_mtx_unlock(&g_dpma_lock);
        return;
    }
    uint32_t pit_wr  = dp_rd(g_dpma.pd, SRAM_DL_PIT_STA3) & 0x3FFFFU;
    uint32_t bat_rd  = dp_rd(g_dpma.pd, SRAM_DL_BAT_STA2) & 0xFFFFU;
    uint32_t frg_rd  = dp_rd(g_dpma.pd, SRAM_DL_FRGBAT_STA2) & 0xFFFFU;
    uint32_t ul0_rd  = (dp_rd(g_dpma.pd, SRAM_UL_CH_STA(0)) >> 16) / 2U;
    uint32_t dl_dbg  = dp_rd(g_dpma.pd, PD_DL_DBG_STA1);
    uint32_t ul_dbg  = dp_rd(g_dpma.pd, PD_UL_DBG_STA2);
    snprintf(out, cap,
             "dpmaif ready=1 tx=%llu(%lluB,drop=%llu) rx=%llu(%lluB,drop=%llu) "
             "pit=%u/%u bat_rd=%u frg_rd=%u ul0=%u/%u dbg=dl:%08x/ul:%08x\n",
             (unsigned long long)g_dpma.tx_pkts, (unsigned long long)g_dpma.tx_bytes,
             (unsigned long long)g_dpma.tx_drops,
             (unsigned long long)g_dpma.rx_pkts, (unsigned long long)g_dpma.rx_bytes,
             (unsigned long long)g_dpma.rx_drops,
             g_dpma.pit_rd, pit_wr, bat_rd, frg_rd, ul0_rd, g_dpma.drb_wr[0],
             dl_dbg, ul_dbg);
    lck_mtx_unlock(&g_dpma_lock);
}
