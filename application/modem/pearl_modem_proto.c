/* SPDX-License-Identifier: MIT
 *
 * Pure C MT6895 (gen98) CCCI/SMEM/CCIF/Runtime/RPC/FS/DPMAIF protocol core.
 * Host-testable with ASan/UBSan and linked directly into XNU.
 */
#include <lk/pearl_modem_proto.h>

static void pmd_zero(void *dst, lk_u32 n)
{
    unsigned char *p = (unsigned char *)dst;
    for (lk_u32 i = 0; i < n; ++i) p[i] = 0;
}

static void pmd_copy(void *dst, const void *src, lk_u32 n)
{
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    for (lk_u32 i = 0; i < n; ++i) d[i] = s[i];
}

static int pmd_streq(const char *a, const char *b)
{
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}

int pmd_sim_eint_attr(unsigned sim, unsigned query, lk_u32 *value)
{
    if (!value) return -13;
    if (sim >= 2U) return -11;
    /* port_rpc.c converts AP microseconds to MD milliseconds and splits
     * IRQ_TYPE_LEVEL_LOW (8) into polarity=0, sensitivity=0. Query order:
     * number, debounce, polarity, sensitivity, socket, dedicated, source. */
    switch (query) {
    case 0U: *value = sim; break;
    case 1U: *value = 10000U / 1000U; break;
    case 2U: *value = 0U; break;
    case 3U: *value = 0U; break;
    case 4U: *value = 0U; break;
    case 5U: *value = 0U; break;
    case 6U: *value = sim + 1U; break;
    default: return -12;
    }
    return 0;
}

/* ---- LK ccci_tag_mem v2 lookup ---- */

int pmd_tag_find(const unsigned char *tag_buf, lk_u32 tag_bytes,
                 const char *want, lk_u32 *data_off, lk_u32 *data_size)
{
    if (!tag_buf || !want || tag_bytes < 76U) return -1;
    lk_u32 off = 0;
    for (unsigned i = 0; i < 64U && off + 76U <= tag_bytes; ++i) {
        char name[65];
        for (unsigned k = 0; k < 64U; ++k) name[k] = (char)tag_buf[off + k];
        name[64] = 0;
        if (!name[0]) break;
        lk_u32 doff = pmd_rd32(tag_buf + off + 64U);
        lk_u32 dsz  = pmd_rd32(tag_buf + off + 68U);
        lk_u32 next = pmd_rd32(tag_buf + off + 72U);
        if (pmd_streq(name, want)) {
            if (doff > tag_bytes || dsz > tag_bytes - doff) return -1;
            if (data_off)  *data_off  = doff;
            if (data_size) *data_size = dsz;
            return 0;
        }
        if (next <= off || next >= tag_bytes) break;
        off = next;
    }
    return -1;
}

static int tag_read_u32(const unsigned char *tb, lk_u32 tsz, const char *name, lk_u32 *out)
{
    lk_u32 off = 0, sz = 0;
    if (pmd_tag_find(tb, tsz, name, &off, &sz) || sz < 4U) return -1;
    *out = pmd_rd32(tb + off);
    return 0;
}

/* ---- MT6895 gen98 Bank4 NC & Cacheable SMEM layout ---- */

struct nc_default_spec {
    unsigned char  id;
    unsigned char  flags;
    lk_u32 size;
};

static const struct nc_default_spec k_nc_fat[] = {
    { PMD_SMEM_RAW_DFD,          0,                  0 },
    { PMD_SMEM_RAW_UDC_DATA,     0,                  0 },
    { PMD_SMEM_MD_WIFI_PROXY,    0,                  0 },
    { PMD_SMEM_RAW_AMMS_POS,     PMD_SMF_NCLR_FIRST, 0 },
    { PMD_SMEM_RAW_MDCCCI_DBG,   0,                  2U * 1024U },
    { PMD_SMEM_RAW_MDSS_DBG,     0,                  14U * 1024U },
    { PMD_SMEM_RAW_RESERVED,     0,                  42U * 1024U },
    { PMD_SMEM_RAW_RUNTIME_DATA, 0,                  4U * 1024U },
    { PMD_SMEM_RAW_FORCE_ASSERT, 0,                  1U * 1024U },
    { PMD_SMEM_LOW_POWER,        0,                  512U },
    { PMD_SMEM_RAW_DBM,          0,                  512U },
    { PMD_SMEM_CCISM_SCP,        0,                  32U * 1024U },
    { PMD_SMEM_RAW_CCB_CTRL,     PMD_SMF_NCLR_FIRST, 4U * 1024U },
    { PMD_SMEM_RAW_NETD,         0,                  8U * 1024U },
    { PMD_SMEM_RAW_USB,          0,                  4U * 1024U },
    { PMD_SMEM_RAW_AUDIO,        PMD_SMF_NCLR_FIRST, 52U * 1024U },
    { PMD_SMEM_CCISM_MCU,        PMD_SMF_NCLR_FIRST, 721U * 1024U },
    { PMD_SMEM_CCISM_MCU_EXP,    PMD_SMF_NCLR_FIRST, 121U * 1024U },
    { PMD_SMEM_RESERVED,         0,                  18U * 1024U },
    { PMD_SMEM_MD_DRDI,          PMD_SMF_NCLR_FIRST, 64U * 1024U },
};

static const unsigned char k_c_order[] = {
    PMD_SMEM_RAW_MD_CONSYS,
    PMD_SMEM_MD_NVRAM_CACHE,
    PMD_SMEM_CCB_DHL,
    PMD_SMEM_CCB_MD_MONITOR,
    PMD_SMEM_CCB_META,
    PMD_SMEM_RAW_DHL,
    PMD_SMEM_RAW_MDM,
    PMD_SMEM_RAW_UDC_DESCTAB,
    PMD_SMEM_RAW_USIP,
};

/* struct nc_smem_node { u32 ap_offset, md_offset, size, id; } (16 bytes) */
static int find_nc_ext(const unsigned char *tb, lk_u32 tsz, lk_u32 ext_off,
                       lk_u32 ext_num, lk_u32 id, lk_u32 *ap_off, lk_u32 *size)
{
    for (lk_u32 i = 0; i < ext_num; ++i) {
        lk_u32 p = ext_off + i * 16U;
        if (p + 16U > tsz) break;
        if (pmd_rd32(tb + p + 12U) == id) {
            if (ap_off) *ap_off = pmd_rd32(tb + p + 0U);
            if (size)   *size   = pmd_rd32(tb + p + 8U);
            return 1;
        }
    }
    return 0;
}

/* struct _csmem_item { u64 addr; u32 md_offset, size, id, pad; } (24 bytes on arm64) */
static int find_c_item(const unsigned char *tb, lk_u32 tsz, lk_u32 lay_off,
                       lk_u32 item_cnt, lk_u32 item_stride, lk_u32 id,
                       lk_u32 *md_off, lk_u32 *size)
{
    for (lk_u32 i = 0; i < item_cnt; ++i) {
        lk_u32 p = lay_off + i * item_stride;
        if (p + 20U > tsz) break;
        if (pmd_rd32(tb + p + 16U) == id) {
            if (md_off) *md_off = pmd_rd32(tb + p + 8U);
            if (size)   *size   = pmd_rd32(tb + p + 12U);
            return 1;
        }
    }
    return 0;
}

int pmd_build_mem_plan(const struct pearl_modem_config *cfg,
                       const unsigned char *tag_buf, lk_u32 tag_bytes,
                       struct pmd_mem_plan *plan)
{
    if (!cfg || !plan) return -1;
    pmd_zero(plan, sizeof(*plan));

    /* Defaults from FDT reserved-memory (always valid even if tag table lacks an entry). */
    plan->md_bank0_phy  = cfg->md_mem_count ? cfg->md_mem[0].base : 0xD0000000ULL;
    plan->md_bank0_size = cfg->md_mem_count ? (lk_u32)cfg->md_mem[0].size : 0x02640000U;
    plan->md_img_size   = plan->md_bank0_size;
    plan->nc_ap_phy     = cfg->nc_smem.base;
    plan->nc_size       = (lk_u32)cfg->nc_smem.size;
    plan->c_ap_phy      = cfg->c_smem.base;
    plan->c_size        = (lk_u32)cfg->c_smem.size;
    plan->c_md_offset   = 0x08000000U;

    lk_u32 ext_off = 0, ext_sz = 0, ext_num = 0;
    lk_u32 c_lay_off = 0, c_lay_sz = 0, c_cnt = 0, c_stride = 24U;
    lk_u32 ccb_legacy_sz = 0;

    if (tag_buf && tag_bytes >= 76U) {
        /* Count tags for diagnostics. */
        lk_u32 off = 0;
        for (unsigned i = 0; i < 64U && off + 76U <= tag_bytes; ++i) {
            if (!tag_buf[off]) break;
            plan->tag_count++;
            lk_u32 next = pmd_rd32(tag_buf + off + 72U);
            if (next <= off || next >= tag_bytes) break;
            off = next;
        }

        /* hdr_tbl_inf: struct _modem_info (24 B) -> exact md_resv_mem_addr/size. */
        lk_u32 hcnt = 0, hoff = 0, hsz = 0;
        if (!tag_read_u32(tag_buf, tag_bytes, "hdr_count", &hcnt) &&
            !pmd_tag_find(tag_buf, tag_bytes, "hdr_tbl_inf", &hoff, &hsz)) {
            for (lk_u32 i = 0; i < hcnt && (i + 1U) * 24U <= hsz; ++i) {
                const unsigned char *mi = tag_buf + hoff + i * 24U;
                if (mi[12] == 0) { /* md_id == MD_SYS1 */
                    lk_u64 ba = pmd_rd64(mi);
                    lk_u32 sz = pmd_rd32(mi + 8U);
                    if (ba && sz) {
                        plan->md_bank0_phy  = ba;
                        plan->md_bank0_size = sz;
                    }
                    break;
                }
            }
        }
        lk_u32 tmp = 0;
        if (!tag_read_u32(tag_buf, tag_bytes, "md1img", &tmp) && tmp)
            plan->md_img_size = tmp;

        /* smem_layout: struct _smem_layout (36 B). */
        lk_u32 soff = 0, ssz = 0;
        if (!pmd_tag_find(tag_buf, tag_bytes, "smem_layout", &soff, &ssz) && ssz >= 20U) {
            lk_u64 base = pmd_rd64(tag_buf + soff);
            lk_u32 md1_off = pmd_rd32(tag_buf + soff + 8U);
            lk_u32 md1_sz  = pmd_rd32(tag_buf + soff + 12U);
            if (base && md1_sz) {
                plan->nc_ap_phy = base + md1_off;
                plan->nc_size   = md1_sz;
            }
        }

        if (!tag_read_u32(tag_buf, tag_bytes, "md1_smem_cahce_offset", &tmp) ||
            !tag_read_u32(tag_buf, tag_bytes, "md1_smem_cache_offset", &tmp)) {
            if (tmp) plan->c_md_offset = tmp;
        }
        if (!tag_read_u32(tag_buf, tag_bytes, "mtee_support", &tmp))
            plan->mtee_support = tmp;

        /* nc_smem_info_ext_num / nc_smem_info_ext. */
        if (!tag_read_u32(tag_buf, tag_bytes, "nc_smem_info_ext_num", &ext_num) &&
            ext_num > 0 && ext_num <= 64U &&
            !pmd_tag_find(tag_buf, tag_bytes, "nc_smem_info_ext", &ext_off, &ext_sz)) {
            if (ext_num * 16U > ext_sz) ext_num = ext_sz / 16U;
        } else {
            ext_num = 0;
        }

        /* md1_bank4_cache_info / md1_bank4_cache_layout. */
        lk_u32 cioff = 0, cisz = 0;
        if (!pmd_tag_find(tag_buf, tag_bytes, "md1_bank4_cache_info", &cioff, &cisz) && cisz >= 20U) {
            lk_u64 caddr = pmd_rd64(tag_buf + cioff);
            lk_u32 csiz  = pmd_rd32(tag_buf + cioff + 12U);
            lk_u32 cnt   = pmd_rd32(tag_buf + cioff + 16U);
            if (caddr && csiz) {
                plan->c_ap_phy = caddr;
                plan->c_size   = csiz;
            }
            if (cnt > 0 && cnt <= 32U &&
                !pmd_tag_find(tag_buf, tag_bytes, "md1_bank4_cache_layout", &c_lay_off, &c_lay_sz)) {
                c_stride = (c_lay_sz == cnt * 20U) ? 20U : 24U;
                if (cnt * c_stride <= c_lay_sz) c_cnt = cnt;
            }
        }
        lk_u32 ccboff = 0, ccbsz = 0;
        if (!pmd_tag_find(tag_buf, tag_bytes, "ccb_info", &ccboff, &ccbsz) && ccbsz >= 12U) {
            ccb_legacy_sz = pmd_rd32(tag_buf + ccboff + 8U);
        }
    }

    plan->nc_md_base = 0x40000000U + (lk_u32)(plan->nc_ap_phy & 0x01FFFFFFULL);
    plan->c_md_base  = 0x40000000U + plan->c_md_offset + (lk_u32)(plan->c_ap_phy & 0x000FFFFFULL);

    /* Populate NC SMEM table (md1_6297_noncacheable_fat). */
    lk_u32 prev_end = 0;
    for (unsigned i = 0; i < sizeof(k_nc_fat) / sizeof(k_nc_fat[0]); ++i) {
        lk_u32 id   = k_nc_fat[i].id;
        lk_u32 off  = 0;
        lk_u32 size = k_nc_fat[i].size;
        if (!find_nc_ext(tag_buf, tag_bytes, ext_off, ext_num, id, &off, &size)) {
            off = (i == 0) ? 0U : prev_end;
        } else if (i > 0 && off == 0) {
            off = prev_end;
        }
        struct pmd_smem_region *r = &plan->reg[id];
        r->present = 1U;
        r->flags   = k_nc_fat[i].flags;
        r->ap_off  = off;
        r->ap_phy  = plan->nc_ap_phy + off;
        r->md_phy  = plan->nc_md_base + off;
        r->size    = size;
        prev_end   = off + size;
    }

    /* Populate Cacheable SMEM table (md1_6297_cacheable). */
    lk_u32 ccb_off = 0, ccb_sz = 0;
    if (!find_c_item(tag_buf, tag_bytes, c_lay_off, c_cnt, c_stride,
                     PMD_SMEM_CCB_DHL, &ccb_off, &ccb_sz)) {
        ccb_sz = ccb_legacy_sz;
    }
    const lk_u32 ccb_min = 2U * 1024U * 1024U;
    lk_u32 c_prev_end = 0;
    for (unsigned i = 0; i < sizeof(k_c_order) / sizeof(k_c_order[0]); ++i) {
        lk_u32 id  = k_c_order[i];
        lk_u32 off = 0, sz = 0;
        lk_u32 fl  = PMD_SMF_CACHEABLE;
        if (id == PMD_SMEM_RAW_MD_CONSYS || id == PMD_SMEM_RAW_USIP)
            fl |= PMD_SMF_NCLR_FIRST;
        if (id == PMD_SMEM_CCB_DHL || id == PMD_SMEM_CCB_MD_MONITOR || id == PMD_SMEM_CCB_META) {
            off = ccb_off;
            sz  = (ccb_sz > ccb_min) ? ccb_min : 0U;
        } else if (id == PMD_SMEM_RAW_DHL || id == PMD_SMEM_RAW_MDM) {
            off = (ccb_sz > ccb_min) ? (ccb_off + ccb_min) : ccb_off;
            sz  = (ccb_sz > ccb_min) ? (ccb_sz - ccb_min) : 0U;
        } else {
            if (!find_c_item(tag_buf, tag_bytes, c_lay_off, c_cnt, c_stride, id, &off, &sz)) {
                off = (i == 0) ? 0U : c_prev_end;
                sz  = 0U;
            }
        }
        struct pmd_smem_region *r = &plan->reg[id];
        r->present = 1U;
        r->flags   = fl;
        r->ap_off  = off;
        r->ap_phy  = plan->c_ap_phy + off;
        r->md_phy  = plan->c_md_base + off;
        r->size    = sz;
        c_prev_end = off + sz;
    }

    return 0;
}

/* ---- CCB 20-entry control page (exact MT6895 port_smem.c ccb_configs[]) ---- */

struct ccb_cfg_entry {
    lk_u32 dl_page;
    lk_u32 ul_page;
    lk_u32 dl_buf;
    lk_u32 ul_buf;
};

static const struct ccb_cfg_entry k_ccb_cfg[PMD_CCB_CONFIG_COUNT] = {
    { 1024U,      1024U,      1024U * 32U,     1024U * 32U }, /* Ctrl */
    { 20U*1024U,  128U,       20U*1024U * 6U,  128U        }, /* exception */
    { 512U,       1024U,      512U * 72U,      1024U * 32U }, /* PS */
    { 512U,       128U,       512U * 64U,      128U        }, /* HWLOGGER1 */
    { 512U,       128U,       512U * 64U,      128U        }, /* HWLOGGER2 */
    { 512U,       128U,       512U * 256U,     128U        }, /* HWLOGGER3 */
    { 128U,       128U,       128U,            128U        },
    { 128U,       128U,       128U,            128U        },
    { 128U,       128U,       128U,            128U        },
    { 128U,       128U,       128U,            128U        },
    { 128U,       128U,       128U,            128U        },
    { 128U,       128U,       128U,            128U        },
    { 128U,       128U,       128U,            128U        },
    { 128U,       128U,       128U,            128U        },
    { 128U,       128U,       128U,            128U        },
    { 128U,       128U,       128U,            128U        },
    { 128U,       128U,       128U,            128U        },
    { 128U,       128U,       128U * 5U,       128U        }, /* dummy pad */
    { 512U,       1024U,      512U * 32U,      1024U * 16U }, /* MDM */
    { 65U*1024U,  65U*1024U,  65U*1024U * 8U,  65U*1024U * 8U }, /* META */
};

void pmd_init_ccb_ctrl_page(unsigned char *dst, lk_u32 cap)
{
    if (!dst || cap < PMD_CCB_CTRL_BYTES) return;
    pmd_zero(dst, PMD_CCB_CTRL_BYTES);
    for (unsigned i = 0; i < PMD_CCB_CONFIG_COUNT; ++i) {
        unsigned char *h = dst + i * 64U;
        pmd_wr32(h + 0x00U, PMD_CCB_GUARD_MAGIC);
        pmd_wr32(h + 0x14U, k_ccb_cfg[i].dl_page);
        pmd_wr32(h + 0x18U, k_ccb_cfg[i].dl_buf);
        pmd_wr32(h + 0x1CU, PMD_CCB_GUARD_MAGIC);
        pmd_wr32(h + 0x20U, PMD_CCB_GUARD_MAGIC);
        pmd_wr32(h + 0x34U, k_ccb_cfg[i].ul_page);
        pmd_wr32(h + 0x38U, k_ccb_cfg[i].ul_buf);
        pmd_wr32(h + 0x3CU, PMD_CCB_GUARD_MAGIC);
    }
}

/* ---- Gen98 CCIF Ring Buffers ---- */

static const lk_u16 k_rxq_kib[PMD_CCIF_Q_NUM] = { 80, 80, 40, 80, 20, 20, 48, 0, 8, 16, 0, 0, 0, 0, 0, 0 };
static const lk_u16 k_txq_kib[PMD_CCIF_Q_NUM] = { 128, 40, 8, 40, 20, 20, 48, 0, 8, 16, 0, 0, 0, 0, 0, 0 };
static const lk_u16 k_exq_kib[PMD_CCIF_Q_NUM] = { 12, 32, 8, 0, 0, 0, 8, 0, 0, 0, 0, 0, 0, 0, 0, 0 };

#define PMD_RB_CTL_LEN 40U /* 8 hdr + 24 ctl + 8 ftr */

static lk_u32 ring_setup(unsigned char *nc, lk_u32 off, lk_u32 rx_len, lk_u32 tx_len,
                         struct pmd_ring_desc *out)
{
    lk_u32 total = PMD_RB_CTL_LEN + rx_len + tx_len;
    pmd_zero(nc + off, total);
    pmd_wr32(nc + off + 0U, PMD_RBF_HEADER_MAGIC);
    pmd_wr32(nc + off + 4U, PMD_RBF_HEADER_MAGIC);
    pmd_wr32(nc + off + total - 8U, PMD_RBF_FOOTER_MAGIC);
    pmd_wr32(nc + off + total - 4U, PMD_RBF_FOOTER_MAGIC);
    lk_u32 ctl = off + 8U;
    pmd_wr32(nc + ctl + 8U,  rx_len);
    pmd_wr32(nc + ctl + 20U, tx_len);
    out->ctl_off = ctl;
    out->rx_len  = rx_len;
    out->tx_len  = tx_len;
    return total;
}

int pmd_init_ccif_rings(unsigned char *nc_buf, lk_u32 nc_bytes,
                        struct pmd_mem_plan *plan,
                        struct pmd_ring_desc normal_q[PMD_CCIF_Q_NUM],
                        struct pmd_ring_desc exp_q[PMD_CCIF_Q_NUM])
{
    if (!nc_buf || !plan || !normal_q || !exp_q) return -1;
    struct pmd_smem_region *rn = &plan->reg[PMD_SMEM_CCISM_MCU];
    struct pmd_smem_region *re = &plan->reg[PMD_SMEM_CCISM_MCU_EXP];
    if (!rn->present || !re->present ||
        rn->ap_off + rn->size > nc_bytes ||
        re->ap_off + re->size > nc_bytes)
        return -1;

    lk_u32 off = 0;
    for (unsigned i = 0; i < PMD_CCIF_Q_NUM; ++i) {
        lk_u32 rx = (lk_u32)k_rxq_kib[i] * 1024U;
        lk_u32 tx = (lk_u32)k_txq_kib[i] * 1024U;
        lk_u32 need = PMD_RB_CTL_LEN + rx + tx;
        if (off + need > rn->size) return -1;
        off += ring_setup(nc_buf, rn->ap_off + off, rx, tx, &normal_q[i]);
    }
    rn->size = off; /* Match md_ccif_normal_ring_buf_init: exact used size. */

    lk_u32 eoff = 0;
    for (unsigned i = 0; i < PMD_CCIF_Q_NUM; ++i) {
        lk_u32 sz = (lk_u32)k_exq_kib[i] * 1024U;
        lk_u32 need = PMD_RB_CTL_LEN + sz + sz;
        if (eoff + need > re->size) return -1;
        eoff += ring_setup(nc_buf, re->ap_off + eoff, sz, sz, &exp_q[i]);
    }
    re->size = eoff;
    return 0;
}

static lk_u32 vrd32(volatile unsigned char *b, lk_u32 off)
{
    return (lk_u32)b[off] | ((lk_u32)b[off + 1U] << 8) |
           ((lk_u32)b[off + 2U] << 16) | ((lk_u32)b[off + 3U] << 24);
}

static void vwr32(volatile unsigned char *b, lk_u32 off, lk_u32 v)
{
    b[off]      = (unsigned char)(v & 0xFFU);
    b[off + 1U] = (unsigned char)((v >> 8) & 0xFFU);
    b[off + 2U] = (unsigned char)((v >> 16) & 0xFFU);
    b[off + 3U] = (unsigned char)((v >> 24) & 0xFFU);
}

static void ring_copy_out(volatile unsigned char *nc, lk_u32 buf_off, lk_u32 len,
                          lk_u32 pos, unsigned char *dst, lk_u32 n)
{
    for (lk_u32 i = 0; i < n; ++i) {
        dst[i] = nc[buf_off + pos];
        if (++pos >= len) pos = 0;
    }
}

static void ring_copy_in(volatile unsigned char *nc, lk_u32 buf_off, lk_u32 len,
                         lk_u32 pos, const unsigned char *src, lk_u32 n)
{
    for (lk_u32 i = 0; i < n; ++i) {
        nc[buf_off + pos] = src[i];
        if (++pos >= len) pos = 0;
    }
}

int pmd_ring_read(volatile unsigned char *nc_buf, const struct pmd_ring_desc *q,
                  unsigned char *out, lk_u32 out_cap, lk_u32 *out_len)
{
    if (!nc_buf || !q || !q->rx_len || !out || !out_len) return 0;
    lk_u32 rd = vrd32(nc_buf, q->ctl_off + 0U);
    lk_u32 wr = vrd32(nc_buf, q->ctl_off + 4U);
    lk_u32 len = q->rx_len;
    lk_u32 buf = q->ctl_off + 24U;
    if (rd >= len || wr >= len) return -1;
    lk_u32 avail = (wr >= rd) ? (wr - rd) : (wr + len - rd);
    if (avail < 32U) return 0; /* 8 header + 16 ccci_header + 8 footer */

    unsigned char hbytes[8], fbytes[8];
    ring_copy_out(nc_buf, buf, len, rd, hbytes, 8U);
    if (pmd_rd32(hbytes) != PMD_PKT_HEADER_MAGIC) return -2;
    lk_u32 pkg = pmd_rd32(hbytes + 4U);
    if (pkg < 16U || pkg > len) return -3;
    lk_u32 frame = (8U + pkg + 8U + 7U) & ~7U;
    if (frame > avail) return 0;

    lk_u32 fpos = (rd + frame - 8U) % len;
    ring_copy_out(nc_buf, buf, len, fpos, fbytes, 8U);
    if (pmd_rd32(fbytes) != PMD_PKT_FOOTER_MAGIC ||
        pmd_rd32(fbytes + 4U) != PMD_PKT_FOOTER_MAGIC)
        return -4;

    lk_u32 dpos = (rd + 8U) % len;
    lk_u32 copy_n = (pkg < out_cap) ? pkg : out_cap;
    ring_copy_out(nc_buf, buf, len, dpos, out, copy_n);
    lk_u32 new_rd = (rd + frame) % len;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    vwr32(nc_buf, q->ctl_off + 0U, new_rd);
    *out_len = pkg;
    return 1;
}

int pmd_ring_write(volatile unsigned char *nc_buf, const struct pmd_ring_desc *q,
                   const struct pmd_ccci_hdr *hdr,
                   const unsigned char *payload, lk_u32 payload_len)
{
    if (!nc_buf || !q || !q->tx_len || !hdr) return -1;
    lk_u32 pkg   = 16U + payload_len;
    lk_u32 frame = (8U + pkg + 8U + 7U) & ~7U;
    lk_u32 len   = q->tx_len;
    if (frame + 8U > len) return -1;

    lk_u32 rd = vrd32(nc_buf, q->ctl_off + 12U);
    lk_u32 wr = vrd32(nc_buf, q->ctl_off + 16U);
    if (rd >= len || wr >= len) return -2;
    lk_u32 used = (wr >= rd) ? (wr - rd) : (wr + len - rd);
    if (len - used <= frame + 8U) return -3; /* ring full */

    lk_u32 buf = q->ctl_off + 24U + q->rx_len;
    unsigned char magic[8], hbuf[16], pad[8], foot[8];
    pmd_wr32(magic, PMD_PKT_HEADER_MAGIC);
    pmd_wr32(magic + 4U, pkg);
    pmd_wr32(hbuf + 0U, hdr->data0);
    pmd_wr32(hbuf + 4U, hdr->data1);
    pmd_wr32(hbuf + 8U, hdr->ch_seq);
    pmd_wr32(hbuf + 12U, hdr->reserved);
    pmd_zero(pad, sizeof(pad));
    pmd_wr32(foot, PMD_PKT_FOOTER_MAGIC);
    pmd_wr32(foot + 4U, PMD_PKT_FOOTER_MAGIC);

    lk_u32 p = wr;
    ring_copy_in(nc_buf, buf, len, p, magic, 8U);     p = (p + 8U) % len;
    ring_copy_in(nc_buf, buf, len, p, hbuf, 16U);     p = (p + 16U) % len;
    if (payload_len && payload) {
        ring_copy_in(nc_buf, buf, len, p, payload, payload_len);
        p = (p + payload_len) % len;
    }
    lk_u32 pad_len = frame - 8U - pkg - 8U;
    if (pad_len) {
        ring_copy_in(nc_buf, buf, len, p, pad, pad_len);
        p = (p + pad_len) % len;
    }
    ring_copy_in(nc_buf, buf, len, p, foot, 8U);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    vwr32(nc_buf, q->ctl_off + 16U, (wr + frame) % len);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    return 0;
}

/* ---- HS1 -> AP Runtime Data + ap_query_md_feature_v2_1 ---- */

enum {
    FT_NOT_EXIST = 0,
    FT_NOT_SUP   = 1,
    FT_MUST      = 2,
    FT_OPT       = 3,
    FT_BACKWARD  = 4,
};

static int rt_append(unsigned char *buf, lk_u32 cap, lk_u32 *pos,
                     unsigned char fid, unsigned char sup_byte, const lk_u32 *words, lk_u32 word_count)
{
    lk_u32 dlen = word_count * 4U;
    if (*pos + 8U + dlen > cap) return -1;
    buf[*pos + 0U] = fid;
    buf[*pos + 1U] = sup_byte;
    buf[*pos + 2U] = 0;
    buf[*pos + 3U] = 0;
    pmd_wr32(buf + *pos + 4U, dlen);
    *pos += 8U;
    for (lk_u32 i = 0; i < word_count; ++i) {
        pmd_wr32(buf + *pos, words[i]);
        *pos += 4U;
    }
    return 0;
}

static int rt_append_shm(unsigned char *buf, lk_u32 cap, lk_u32 *pos,
                         unsigned char fid, unsigned char sup_byte, const struct pmd_mem_plan *plan, lk_u32 uid)
{
    lk_u32 w[2] = { 0, 0 };
    if (uid < PMD_SMEM_MAX && plan->reg[uid].present) {
        w[0] = plan->reg[uid].md_phy;
        w[1] = plan->reg[uid].size;
    }
    return rt_append(buf, cap, pos, fid, sup_byte, w, 2U);
}

int pmd_build_runtime_data(const struct pmd_mem_plan *plan,
                           const unsigned char md_features[64],
                           lk_u32 random_seed, lk_u64 epoch_sec,
                           unsigned char *rt_buf, lk_u32 rt_cap, lk_u32 *rt_used,
                           unsigned char ap_query_out[156])
{
    if (!plan || !md_features || !rt_buf || rt_cap < 0x800U || !rt_used || !ap_query_out)
        return -1;

    /* Match MT6895 config_ap_side_feature(). */
    unsigned char ap_mask[64];
    pmd_zero(ap_mask, sizeof(ap_mask));
    ap_mask[0]  = FT_MUST; /* BOOT_INFO */
    ap_mask[1]  = FT_MUST; /* EXCEPTION_SHARE_MEMORY */
    ap_mask[2]  = FT_MUST; /* CCIF_SHARE_MEMORY */
    ap_mask[3]  = FT_NOT_SUP;
    ap_mask[4]  = FT_NOT_SUP;
    ap_mask[5]  = FT_MUST; /* MISC_INFO_HIF_DMA_REMAP */
    ap_mask[6]  = FT_MUST; /* MISC_INFO_RTC_32K_LESS */
    ap_mask[7]  = FT_MUST; /* MISC_INFO_RANDOM_SEED_NUM */
    ap_mask[8]  = FT_MUST; /* MISC_INFO_GPS_COCLOCK */
    ap_mask[9]  = FT_MUST; /* MISC_INFO_SBP_ID */
    ap_mask[10] = FT_MUST; /* MISC_INFO_CCCI */
    ap_mask[11] = FT_MUST; /* MISC_INFO_CLIB_TIME */
    ap_mask[12] = FT_MUST; /* MISC_INFO_C2K */
    ap_mask[13] = FT_OPT;  /* MD_IMAGE_START_MEMORY */
    ap_mask[14] = FT_MUST; /* CCISM_SHARE_MEMORY (SCP) */
    ap_mask[15] = FT_MUST; /* CCB_SHARE_MEMORY */
    ap_mask[16] = FT_MUST; /* DHL_RAW_SHARE_MEMORY */
    ap_mask[17] = FT_MUST; /* DT_NETD_SHARE_MEMORY */
    ap_mask[18] = FT_MUST; /* DT_USB_SHARE_MEMORY */
    ap_mask[19] = FT_MUST; /* EE_AFTER_EPOF */
    ap_mask[20] = FT_MUST; /* AP_CCMNI_MTU */
    ap_mask[21] = FT_NOT_SUP;
    ap_mask[24] = FT_NOT_SUP;
    ap_mask[25] = FT_MUST; /* LWA_SHARE_MEMORY */
    ap_mask[26] = FT_MUST; /* AUDIO_RAW_SHARE_MEMORY */
    ap_mask[27] = FT_MUST; /* MULTI_MD_MPU */
    ap_mask[28] = FT_MUST; /* CCISM_SHARE_MEMORY_EXP */
    ap_mask[29] = plan->sib_size ? FT_MUST : FT_NOT_SUP;
    ap_mask[30] = FT_MUST; /* MD_CONSYS_SHARE_MEMORY */
    ap_mask[31] = FT_OPT;  /* MD_USIP_SHARE_MEMORY */
    ap_mask[32] = FT_OPT;  /* MD_MTEE_SHARE_MEMORY_ENABLE */
    ap_mask[33] = (plan->reg[PMD_SMEM_RAW_AMMS_POS].size > 0) ? FT_MUST : FT_NOT_SUP;
    ap_mask[34] = (plan->reg[PMD_SMEM_RAW_UDC_DATA].size > 0 &&
                   plan->reg[PMD_SMEM_RAW_UDC_DESCTAB].size > 0) ? FT_MUST : FT_NOT_SUP;
    ap_mask[35] = FT_OPT;  /* MD_WIFI_PROXY_SHARE_MEMORY */
    ap_mask[36] = FT_MUST; /* NVRAM_CACHE_SHARE_MEMORY */
    ap_mask[37] = FT_NOT_SUP;
    ap_mask[38] = FT_OPT;  /* MD_MEM_AP_VIEW_INF */
    ap_mask[45] = FT_MUST; /* AMMS_DRDI_COPY */

    pmd_zero(rt_buf, rt_cap);
    lk_u32 pos = 0;

    for (unsigned i = 0; i < 64U; ++i) {
        unsigned char mm = md_features[i] & 0x0FU;
        unsigned char mv = (md_features[i] >> 4) & 0x0FU;
        unsigned char am = ap_mask[i];
        unsigned char av = 0U;

        if (mm == FT_MUST && am < FT_MUST) return -2;

        unsigned char sm = mm, sv = mv;
        if (mm == FT_OPT) {
            if (mv == av && am >= FT_MUST) { sm = FT_MUST; sv = av; }
            else { sm = FT_NOT_SUP; sv = av; }
        } else if (mm == FT_BACKWARD) {
            if (mv >= av) { sm = FT_MUST; sv = av; }
            else { sm = FT_NOT_SUP; sv = av; }
        }
        unsigned char sup = (unsigned char)((sm & 0x0FU) | ((sv & 0x0FU) << 4));
        if (sm != FT_MUST) {
            if (rt_append(rt_buf, rt_cap, &pos, (unsigned char)i, sup, 0, 0)) return -3;
            continue;
        }

        lk_u32 w[12];
        pmd_zero(w, sizeof(w));
        int rc = 0;
        switch (i) {
        case 0: /* BOOT_INFO: normal boot mode 0, boot_attributes 0 (stock pearl) */
            w[0] = PMD_CH_CONTROL_RX;
            w[1] = 0U;
            rc = rt_append(rt_buf, rt_cap, &pos, (unsigned char)i, sup, w, 4U);
            break;
        case 1: /* EXCEPTION_SHARE_MEMORY */
            w[0] = plan->reg[PMD_SMEM_RAW_MDCCCI_DBG].md_phy;
            w[1] = 64U * 1024U;
            rc = rt_append(rt_buf, rt_cap, &pos, (unsigned char)i, sup, w, 2U);
            break;
        case 2:  rc = rt_append_shm(rt_buf, rt_cap, &pos, (unsigned char)i, sup, plan, PMD_SMEM_CCISM_MCU); break;
        case 3:  rc = rt_append_shm(rt_buf, rt_cap, &pos, (unsigned char)i, sup, plan, PMD_SMEM_SMART_LOGGING); break;
        case 4:  rc = rt_append_shm(rt_buf, rt_cap, &pos, (unsigned char)i, sup, plan, PMD_SMEM_RAW_MD2MD); break;
        case 5: case 6: case 8: case 19:
            rc = rt_append(rt_buf, rt_cap, &pos, (unsigned char)i, sup, w, 4U);
            break;
        case 7: /* RANDOM_SEED */
            w[0] = random_seed;
            rc = rt_append(rt_buf, rt_cap, &pos, (unsigned char)i, sup, w, 4U);
            break;
        case 9: /* MISC_INFO_SBP_ID: Pearl NLWCG capability = 0x7D ("N/Lf/Lt/W/C/G") */
            w[0] = 0U;
            w[1] = 0x7DU;
            rc = rt_append(rt_buf, rt_cap, &pos, (unsigned char)i, sup, w, 4U);
            break;
        case 10: /* MISC_INFO_CCCI: seq check + status poll */
            w[0] = 3U;
            rc = rt_append(rt_buf, rt_cap, &pos, (unsigned char)i, sup, w, 4U);
            break;
        case 11: /* MISC_INFO_CLIB_TIME */
            w[0] = (lk_u32)(epoch_sec & 0xFFFFFFFFULL);
            w[1] = (lk_u32)(epoch_sec >> 32);
            rc = rt_append(rt_buf, rt_cap, &pos, (unsigned char)i, sup, w, 4U);
            break;
        case 12: /* MISC_INFO_C2K: BIT(2) set when "C" is in runtime RAT (0x7D) */
            w[0] = 4U;
            rc = rt_append(rt_buf, rt_cap, &pos, (unsigned char)i, sup, w, 4U);
            break;
        case 13: /* MD_IMAGE_START_MEMORY */
            w[0] = (lk_u32)plan->md_bank0_phy;
            w[1] = plan->md_img_size;
            rc = rt_append(rt_buf, rt_cap, &pos, (unsigned char)i, sup, w, 2U);
            break;
        case 14: rc = rt_append_shm(rt_buf, rt_cap, &pos, (unsigned char)i, sup, plan, PMD_SMEM_CCISM_SCP); break;
        case 15: /* CCB_SHARE_MEMORY: ctrl + sum(CCB_DHL..CCB_META) */
            w[0] = plan->reg[PMD_SMEM_RAW_CCB_CTRL].md_phy;
            w[1] = plan->reg[PMD_SMEM_RAW_CCB_CTRL].size;
            w[2] = plan->reg[PMD_SMEM_CCB_DHL].md_phy;
            w[3] = plan->reg[PMD_SMEM_CCB_DHL].size +
                   plan->reg[PMD_SMEM_CCB_MD_MONITOR].size +
                   plan->reg[PMD_SMEM_CCB_META].size;
            rc = rt_append(rt_buf, rt_cap, &pos, (unsigned char)i, sup, w, 4U);
            break;
        case 16: rc = rt_append_shm(rt_buf, rt_cap, &pos, (unsigned char)i, sup, plan, PMD_SMEM_RAW_DHL); break;
        case 17: rc = rt_append_shm(rt_buf, rt_cap, &pos, (unsigned char)i, sup, plan, PMD_SMEM_RAW_NETD); break;
        case 18: rc = rt_append_shm(rt_buf, rt_cap, &pos, (unsigned char)i, sup, plan, PMD_SMEM_RAW_USB); break;
        case 20: /* AP_CCMNI_MTU: NET_RX_BUF (3584) - 16 = 3568 */
            w[0] = 3568U;
            rc = rt_append(rt_buf, rt_cap, &pos, (unsigned char)i, sup, w, 1U);
            break;
        case 25: rc = rt_append_shm(rt_buf, rt_cap, &pos, (unsigned char)i, sup, plan, PMD_SMEM_RAW_LWA); break;
        case 26: rc = rt_append_shm(rt_buf, rt_cap, &pos, (unsigned char)i, sup, plan, PMD_SMEM_RAW_AUDIO); break;
        case 27: /* MULTI_MD_MPU */
            rc = rt_append(rt_buf, rt_cap, &pos, (unsigned char)i, sup, 0, 0);
            break;
        case 28: rc = rt_append_shm(rt_buf, rt_cap, &pos, (unsigned char)i, sup, plan, PMD_SMEM_CCISM_MCU_EXP); break;
        case 29:
            w[1] = plan->sib_size;
            rc = rt_append(rt_buf, rt_cap, &pos, (unsigned char)i, sup, w, 2U);
            break;
        case 30: rc = rt_append_shm(rt_buf, rt_cap, &pos, (unsigned char)i, sup, plan, PMD_SMEM_RAW_MD_CONSYS); break;
        case 31: rc = rt_append_shm(rt_buf, rt_cap, &pos, (unsigned char)i, sup, plan, PMD_SMEM_RAW_USIP); break;
        case 32:
            w[0] = plan->mtee_support;
            rc = rt_append(rt_buf, rt_cap, &pos, (unsigned char)i, sup, w, 1U);
            break;
        case 33: rc = rt_append_shm(rt_buf, rt_cap, &pos, (unsigned char)i, sup, plan, PMD_SMEM_RAW_AMMS_POS); break;
        case 34:
            w[0] = plan->reg[PMD_SMEM_RAW_UDC_DATA].md_phy;
            w[1] = plan->reg[PMD_SMEM_RAW_UDC_DATA].size;
            w[2] = plan->reg[PMD_SMEM_RAW_UDC_DESCTAB].md_phy;
            w[3] = plan->reg[PMD_SMEM_RAW_UDC_DESCTAB].size;
            rc = rt_append(rt_buf, rt_cap, &pos, (unsigned char)i, sup, w, 4U);
            break;
        case 35: rc = rt_append_shm(rt_buf, rt_cap, &pos, (unsigned char)i, sup, plan, PMD_SMEM_MD_WIFI_PROXY); break;
        case 36: rc = rt_append_shm(rt_buf, rt_cap, &pos, (unsigned char)i, sup, plan, PMD_SMEM_MD_NVRAM_CACHE); break;
        case 38: /* MD_MEM_AP_VIEW_INF: 3 entries x 16 bytes (48 bytes) */
            w[0]  = 0U;
            w[1]  = plan->md_bank0_size;
            w[2]  = (lk_u32)plan->md_bank0_phy;
            w[3]  = (lk_u32)(plan->md_bank0_phy >> 32);
            w[4]  = 0x40000000U;
            w[5]  = plan->nc_size;
            w[6]  = (lk_u32)plan->nc_ap_phy;
            w[7]  = (lk_u32)(plan->nc_ap_phy >> 32);
            w[8]  = 0x40000000U + plan->c_md_offset;
            w[9]  = plan->c_size;
            w[10] = (lk_u32)plan->c_ap_phy;
            w[11] = (lk_u32)(plan->c_ap_phy >> 32);
            rc = rt_append(rt_buf, rt_cap, &pos, (unsigned char)i, sup, w, 12U);
            break;
        case 45: rc = rt_append_shm(rt_buf, rt_cap, &pos, (unsigned char)i, sup, plan, PMD_SMEM_MD_DRDI); break;
        default:
            break;
        }
        if (rc) return -4;
    }

    *rt_used = pos;

    /* Fill struct ap_query_md_feature_v2_1 (156 bytes = 39 u32s). */
    pmd_zero(ap_query_out, 156U);
    lk_u32 rt_md = plan->reg[PMD_SMEM_RAW_RUNTIME_DATA].md_phy;
    pmd_wr32(ap_query_out + 0x00U, PMD_AP_QUERY_MAGIC);
    ap_query_out[0x04U + 1U] = 0x10U; /* feature_set[1]: mask=0, version=1 */
    pmd_wr32(ap_query_out + 0x44U, 2U); /* MULTI_MD_MPU_SUPPORT */
    pmd_wr32(ap_query_out + 0x48U, rt_md);
    pmd_wr32(ap_query_out + 0x4CU, 0x800U);
    pmd_wr32(ap_query_out + 0x50U, rt_md + 0x800U);
    pmd_wr32(ap_query_out + 0x54U, 0x800U);
    pmd_wr32(ap_query_out + 0x58U, plan->nc_md_base);
    pmd_wr32(ap_query_out + 0x5CU, plan->nc_size);
    pmd_wr32(ap_query_out + 0x60U, plan->c_md_base);
    pmd_wr32(ap_query_out + 0x64U, plan->c_size);
    pmd_wr32(ap_query_out + 0x98U, PMD_AP_QUERY_MAGIC);
    return 0;
}

/* ---- LV block codec (RPC & FS) ---- */

int pmd_lv_parse(const unsigned char *buf, lk_u32 bytes,
                 lk_u32 *nblocks, struct pmd_lv out[PMD_LV_MAX])
{
    if (!buf || bytes < 4U || !nblocks || !out) return -1;
    lk_u32 n = pmd_rd32(buf);
    if (n > PMD_LV_MAX) return -1;
    lk_u32 pos = 4U;
    for (lk_u32 i = 0; i < n; ++i) {
        if (pos + 4U > bytes) return -1;
        lk_u32 len = pmd_rd32(buf + pos);
        pos += 4U;
        if (len > bytes - pos) return -1;
        out[i].len  = len;
        out[i].data = buf + pos;
        lk_u32 aligned = (len + 3U) & ~3U;
        if (aligned > bytes - pos) pos = bytes;
        else pos += aligned;
    }
    *nblocks = n;
    return 0;
}

int pmd_lv_append(unsigned char *buf, lk_u32 cap, lk_u32 *pos,
                  const void *data, lk_u32 len)
{
    lk_u32 aligned = (len + 3U) & ~3U;
    if (!buf || !pos || *pos + 4U + aligned > cap) return -1;
    pmd_wr32(buf + *pos, len);
    *pos += 4U;
    if (len && data) pmd_copy(buf + *pos, data, len);
    else if (len) pmd_zero(buf + *pos, len);
    if (aligned > len) pmd_zero(buf + *pos + len, aligned - len);
    *pos += aligned;
    return 0;
}

/* ---- Modem FS path decoding & drive mapping ---- */

int pmd_fs_compact_read(const struct pmd_lv *descriptor, lk_u32 *address,
                        lk_u32 *offset, lk_u32 *size)
{
    if (descriptor->len < 40U) return -1;
    *address = pmd_rd32(descriptor->data + 16U);
    *offset = pmd_rd32(descriptor->data + 20U);
    *size = pmd_rd32(descriptor->data + 32U);
    return 0;
}

int pmd_fs_parse_write_head(const unsigned char *body, lk_u32 len, int more,
                             struct pmd_fs_write_head *head)
{
    if (len < 4U || len > PMD_FS_CONT_MAX || pmd_rd32(body) != 3U) return -1;
    lk_u32 pos = 4U;
    struct pmd_lv fields[2];
    for (unsigned i = 0; i < 2U; ++i) {
        if (len - pos < 4U) return -1;
        lk_u32 size = pmd_rd32(body + pos);
        pos += 4U;
        if (size > len - pos) return -1;
        lk_u32 padded = (size + 3U) & ~3U;
        if (padded > len - pos) return -1;
        fields[i] = (struct pmd_lv){size, body + pos};
        pos += padded;
    }
    if (fields[0].len < 6U || (fields[0].len & 1U) ||
        fields[0].data[1] || fields[0].data[2] != ':' || fields[0].data[3] ||
        fields[1].len < (more ? 32U : 20U) || len - pos < 4U)
        return -1;

    lk_u32 declared = pmd_rd32(body + pos);
    pos += 4U;
    if (!more && declared > len - pos) return -1;
    lk_u32 total = declared;
    if (more) {
        lk_u32 described = pmd_rd32(fields[1].data + 28U);
        if (described > total) total = described;
    }
    *head = (struct pmd_fs_write_head){
        .path = fields[0],
        .data = {declared < len - pos ? declared : len - pos, body + pos},
        .steps = pmd_rd32(fields[1].data),
        .state = pmd_rd32(fields[1].data + 4U),
        .offset = pmd_rd32(fields[1].data + 16U),
        .source = fields[1].len >= 28U ? pmd_rd32(fields[1].data + 24U) : 0U,
        .total = total,
    };
    return 0;
}

int pmd_fs_compact_reply(unsigned char *body, lk_u32 cap, lk_u32 *used,
                         lk_u32 op, lk_u32 steps, lk_u32 status, lk_u32 address,
                         const unsigned char *data, lk_u32 size)
{
    unsigned char result[8], word[4];
    *used = 0;
    pmd_wr32(result, steps ? steps : 0x1dU);
    pmd_wr32(result + 4U, status);
    if (pmd_lv_append(body, cap, used, result, sizeof(result))) return -1;
    pmd_wr32(word, op == PMD_FS_CMPT_WRITE ? 2U : address);
    if (pmd_lv_append(body, cap, used, word, sizeof(word))) return -1;
    pmd_wr32(word, size);
    if (pmd_lv_append(body, cap, used, word, sizeof(word))) return -1;
    if (op == PMD_FS_CMPT_READ)
        return pmd_lv_append(body, cap, used, data, size);
    return 0;
}

lk_u32 pmd_fs_reply_fragment(lk_u32 op, lk_u32 blocks, const unsigned char *body,
                             lk_u32 size, lk_u32 *offset, lk_u32 *data0,
                             unsigned char packet[PMD_FS_PKT_MAX - 16U])
{
    lk_u32 head = *offset == 0 ? 8U : 4U;
    lk_u32 count = size - *offset;
    if (count > PMD_FS_PKT_MAX - 16U - head) count = PMD_FS_PKT_MAX - 16U - head;
    pmd_wr32(packet, op | 0xffff0000U);
    if (head == 8U) pmd_wr32(packet + 4U, blocks);
    if (count) pmd_copy(packet + head, body + *offset, count);
    *offset += count;
    *data0 = *offset < size ? PMD_FS_MORE : 0U;
    return head + count;
}

int pmd_fs_decode_path(const unsigned char *utf16, lk_u32 utf16_bytes,
                       char *ascii_out, lk_u32 ascii_cap)
{
    if (!utf16 || !ascii_out || !ascii_cap) return -1;
    lk_u32 out = 0;
    for (lk_u32 i = 0; i + 1U < utf16_bytes && out + 1U < ascii_cap; i += 2U) {
        lk_u32 ch = (lk_u32)utf16[i] | ((lk_u32)utf16[i + 1U] << 8);
        if (ch == 0U) break;
        ascii_out[out++] = (ch < 128U) ? (char)ch : '?';
    }
    ascii_out[out] = 0;
    return (int)out;
}

int pmd_fs_map_drive(const char *mpath, char *rel_path, lk_u32 rel_cap)
{
    if (!mpath || !rel_path || rel_cap < 8U) return -1;
    char drv = 0;
    const char *rest = mpath;
    if (mpath[0] && mpath[1] == ':') {
        drv = mpath[0];
        if (drv >= 'a' && drv <= 'z') drv = (char)(drv - 'a' + 'A');
        rest = mpath + 2;
        while (*rest == '\\' || *rest == '/') ++rest;
    }

    int idx = -1;
    const char *prefix = "/md/";
    if (drv == 'X') idx = 0;       /* protect1 */
    else if (drv == 'Y') idx = 1;  /* protect2 */
    else if (drv == 'Z') idx = 2;  /* nvdata */
    else if (drv == 'S') { idx = 3; prefix = "/"; }
    else return -1;

    lk_u32 pos = 0;
    while (prefix[pos] && pos + 1U < rel_cap) {
        rel_path[pos] = prefix[pos];
        ++pos;
    }
    while (*rest && pos + 1U < rel_cap) {
        char c = (*rest == '\\') ? '/' : *rest;
        /* Reject path traversal (".."). */
        if (c == '.' && rest[1] == '.') return -1;
        rel_path[pos++] = c;
        ++rest;
    }
    while (pos > 1U && rel_path[pos - 1U] == '/')
        --pos;
    rel_path[pos] = 0;
    return idx;
}

/* ---- MT6895 DPMAIF v3 Bank0/1/4 Bus Remap ---- */

static lk_u32 dpmaif_remap_triplet(lk_u64 base, lk_u32 en_mask)
{
    lk_u32 v = (lk_u32)((base >> 24) & (0x3FEU << 0)) +
               (lk_u32)(((base + 0x2000000ULL) >> 14) & (0x3FEU << 10)) +
               (lk_u32)(((base + 0x4000000ULL) >> 4) & (0x3FEU << 20));
    return v | en_mask;
}

void pmd_dpmaif_remap_words(lk_u64 md_bank0_phy, lk_u32 out[8])
{
    static const lk_u32 k_en[8] = {
        (1U << 20) | (1U << 10) | (1U << 0),
        (1U << 20) | (1U << 10) | (1U << 0),
        (1U << 20) | (1U << 10) | (1U << 0),
        (1U << 20) | (1U << 10) | (1U << 0),
        (1U << 20) | (1U << 10) | (1U << 0),
        (1U << 0), /* Bank1 map7 enabled; Bank4 map0..1 disabled */
        0U,
        0U,
    };
    lk_u64 cur = md_bank0_phy;
    for (unsigned i = 0; i < 8U; ++i) {
        out[i] = dpmaif_remap_triplet(cur, k_en[i]);
        cur += 0x2000000ULL * 3ULL;
    }
}
