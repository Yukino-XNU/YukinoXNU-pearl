/* SPDX-License-Identifier: MIT
 *
 * Host-testable MT6895 (gen98) CCCI/SMEM/CCIF/Runtime/RPC/FS/DPMAIF
 * protocol primitives. Pure C with zero XNU headers.
 */
#ifndef LK_PEARL_MODEM_PROTO_H
#define LK_PEARL_MODEM_PROTO_H

#include <lk/pearl_modem.h>

/* ---- CCCI logical channels ---- */
#define PMD_CH_CONTROL_RX    0U
#define PMD_CH_CONTROL_TX    1U
#define PMD_CH_SYSTEM_RX     2U
#define PMD_CH_SYSTEM_TX     3U
#define PMD_CH_UART2_RX      10U   /* ttyC0 AT RX */
#define PMD_CH_UART2_TX      12U   /* ttyC0 AT TX */
#define PMD_CH_FS_RX         14U
#define PMD_CH_FS_TX         15U
#define PMD_CH_RPC_RX        32U
#define PMD_CH_RPC_TX        33U
#define PMD_CH_STATUS_RX     67U
#define PMD_CH_STATUS_TX     68U
#define PMD_CH_MIPC1_RX      216U  /* ttyCMIPC1 RX */
#define PMD_CH_MIPC1_TX      217U  /* ttyCMIPC1 TX */

/* ---- CCIF queues (gen98: 16 queues, Q0..Q9 active) ---- */
#define PMD_CCIF_Q_NUM       16U
#define PMD_CCIF_Q_CTRL      0U
#define PMD_CCIF_Q_RPC       1U
#define PMD_CCIF_Q_FS        4U
#define PMD_CCIF_Q_AT        5U
#define PMD_CCIF_H2D_SRAM    15U
#define PMD_CCIF_D2H_SRAM    15U
#define PMD_CCIF_EX_INIT     16U
#define PMD_CCIF_EX_CLEARQ   17U
#define PMD_CCIF_EX_CLR_DONE 18U
#define PMD_CCIF_EX_ALLQ_RST 19U

/* ---- Magic constants ---- */
#define PMD_MD_QUERY_MAGIC   0x49434343U  /* "ICCC" */
#define PMD_AP_QUERY_MAGIC   0x43434349U  /* "CCCI" */
#define PMD_INIT_CHK_ID      0x5555FFFFU
#define PMD_NBTR_MAGIC       0x7274626EU  /* "nbtr" */
#define PMD_RBF_HEADER_MAGIC 0xEE0000EEU
#define PMD_RBF_FOOTER_MAGIC 0xFF0000FFU
#define PMD_PKT_HEADER_MAGIC 0xAABBAABBU
#define PMD_PKT_FOOTER_MAGIC 0xCCDDEEFFU
#define PMD_CCB_GUARD_MAGIC  0xEEFF0011U
#define PMD_MTK_SEG_MAGIC    0x58881688U
#define PMD_CCCI_MTU         3456U
#define PMD_FS_PKT_MAX       (PMD_CCCI_MTU + 20U)  /* 3476 */
#define PMD_FS_CONT_MAX      (PMD_FS_PKT_MAX - 20U) /* 3456 */
#define PMD_FS_MORE          0x80000000U            /* CCCI data0, not op */
#define PMD_FS_CMPT_READ     0x1022U
#define PMD_FS_CMPT_WRITE    0x1024U

/* ---- SMEM user IDs (matching MT6895 gen98) ---- */
enum pmd_smem_user {
    PMD_SMEM_RAW_DBM           = 0,
    PMD_SMEM_CCB_DHL           = 1,
    PMD_SMEM_CCB_MD_MONITOR    = 2,
    PMD_SMEM_CCB_META          = 3,
    PMD_SMEM_RAW_CCB_CTRL      = 4,
    PMD_SMEM_RAW_DHL           = 5,
    PMD_SMEM_RAW_MDM           = 6,
    PMD_SMEM_RAW_NETD          = 7,
    PMD_SMEM_RAW_USB           = 8,
    PMD_SMEM_RAW_AUDIO         = 9,
    PMD_SMEM_RAW_DFD           = 10,
    PMD_SMEM_RAW_LWA           = 11,
    PMD_SMEM_RAW_MDCCCI_DBG    = 12,
    PMD_SMEM_RAW_MDSS_DBG      = 13,
    PMD_SMEM_RAW_RUNTIME_DATA  = 14,
    PMD_SMEM_RAW_FORCE_ASSERT  = 15,
    PMD_SMEM_CCISM_SCP         = 16,
    PMD_SMEM_RAW_MD2MD         = 17,
    PMD_SMEM_RAW_RESERVED      = 18,
    PMD_SMEM_CCISM_MCU         = 19,
    PMD_SMEM_CCISM_MCU_EXP     = 20,
    PMD_SMEM_SMART_LOGGING     = 21,
    PMD_SMEM_RAW_MD_CONSYS     = 22,
    PMD_SMEM_RAW_PHY_CAP       = 23,
    PMD_SMEM_RAW_USIP          = 24,
    PMD_SMEM_RAW_UDC_DATA      = 27,
    PMD_SMEM_RAW_UDC_DESCTAB   = 28,
    PMD_SMEM_RAW_AMMS_POS      = 29,
    PMD_SMEM_MD_WIFI_PROXY     = 31,
    PMD_SMEM_MD_NVRAM_CACHE    = 32,
    PMD_SMEM_LOW_POWER         = 33,
    PMD_SMEM_RESERVED          = 40,
    PMD_SMEM_MD_DRDI           = 41,
    PMD_SMEM_MAX               = 42,
};

#define PMD_SMF_NCLR_FIRST  (1U << 0)
#define PMD_SMF_CACHEABLE   (1U << 1)

struct pmd_smem_region {
    lk_u32 present;
    lk_u32 flags;
    lk_u64 ap_phy;
    lk_u32 ap_off;    /* offset within NC or C bank4 */
    lk_u32 md_phy;    /* MD-view address (0x40000000+...) */
    lk_u32 size;
};

struct pmd_mem_plan {
    lk_u64 md_bank0_phy;
    lk_u32 md_bank0_size;
    lk_u32 md_img_size;
    lk_u64 nc_ap_phy;
    lk_u32 nc_md_base;
    lk_u32 nc_size;
    lk_u64 c_ap_phy;
    lk_u32 c_md_base;
    lk_u32 c_size;
    lk_u32 c_md_offset;     /* default 0x08000000 */
    lk_u32 mtee_support;
    lk_u32 sib_size;
    lk_u32 tag_count;
    struct pmd_smem_region reg[PMD_SMEM_MAX];
};

struct pmd_ccci_hdr {
    lk_u32 data0;
    lk_u32 data1;
    lk_u32 ch_seq;   /* bits[15:0]=channel, bits[30:16]=seq, bit[31]=assert */
    lk_u32 reserved;
};

struct pmd_ring_desc {
    lk_u32 ctl_off;  /* offset in NC SMEM of {rx_rd, rx_wr, rx_len, tx_rd, tx_wr, tx_len} */
    lk_u32 rx_len;
    lk_u32 tx_len;
};

/* Parse LK ccci_tag_mem v2 table and compute full MT6895 bank4 NC + C plan. */
int pmd_tag_find(const unsigned char *tag_buf, lk_u32 tag_bytes,
                 const char *want, lk_u32 *data_off, lk_u32 *data_size);
int pmd_build_mem_plan(const struct pearl_modem_config *cfg,
                       const unsigned char *tag_buf, lk_u32 tag_bytes,
                       struct pmd_mem_plan *plan);

/* Build the 20-entry CCB control page (1280 bytes, guard 0xEEFF0011). */
#define PMD_CCB_CONFIG_COUNT 20U
#define PMD_CCB_CTRL_BYTES   (PMD_CCB_CONFIG_COUNT * 64U)
void pmd_init_ccb_ctrl_page(unsigned char *dst, lk_u32 cap);

/* Gen98 CCIF normal & exception ringbuf initialization in NC SMEM. */
int pmd_init_ccif_rings(unsigned char *nc_buf, lk_u32 nc_bytes,
                        struct pmd_mem_plan *plan,
                        struct pmd_ring_desc normal_q[PMD_CCIF_Q_NUM],
                        struct pmd_ring_desc exp_q[PMD_CCIF_Q_NUM]);

/* Read/write one framed CCCI packet on a CCIF ringbuf. */
int pmd_ring_read(volatile unsigned char *nc_buf, const struct pmd_ring_desc *q,
                  unsigned char *out, lk_u32 out_cap, lk_u32 *out_len);
int pmd_ring_write(volatile unsigned char *nc_buf, const struct pmd_ring_desc *q,
                   const struct pmd_ccci_hdr *hdr,
                   const unsigned char *payload, lk_u32 payload_len);

/* Build AP runtime data (in SMEM_USER_RAW_RUNTIME_DATA, <= 0x800 B) and
 * ap_query_md_feature_v2_1 (156 B) from MD HS1 feature_set[64]. */
int pmd_build_runtime_data(const struct pmd_mem_plan *plan,
                           const unsigned char md_features[64],
                           lk_u32 random_seed, lk_u64 epoch_sec,
                           unsigned char *rt_buf, lk_u32 rt_cap, lk_u32 *rt_used,
                           unsigned char ap_query_out[156]);

/* LV block helpers for CCCI_RPC and CCCI_FS. */
#define PMD_LV_MAX 8U
struct pmd_lv {
    lk_u32 len;
    const unsigned char *data;
};
int pmd_lv_parse(const unsigned char *buf, lk_u32 bytes,
                 lk_u32 *nblocks, struct pmd_lv out[PMD_LV_MAX]);
int pmd_lv_append(unsigned char *buf, lk_u32 cap, lk_u32 *pos,
                  const void *data, lk_u32 len);

/* Pearl's captured SIM EINT properties converted to the MD RPC ABI (0..6).
 * sim is zero-based. Returns CCCI query errors -11/-12/-13 on invalid input. */
int pmd_sim_eint_attr(unsigned sim, unsigned query, lk_u32 *value);

int pmd_fs_compact_read(const struct pmd_lv *descriptor, lk_u32 *address,
                        lk_u32 *offset, lk_u32 *size);
struct pmd_fs_write_head {
    struct pmd_lv path, data;
    lk_u32 steps, state, offset, source, total;
};
int pmd_fs_parse_write_head(const unsigned char *body, lk_u32 len, int more,
                             struct pmd_fs_write_head *head);
int pmd_fs_compact_reply(unsigned char *body, lk_u32 cap, lk_u32 *used,
                         lk_u32 op, lk_u32 steps, lk_u32 status, lk_u32 address,
                         const unsigned char *data, lk_u32 size);
lk_u32 pmd_fs_reply_fragment(lk_u32 op, lk_u32 blocks, const unsigned char *body,
                             lk_u32 size, lk_u32 *offset, lk_u32 *data0,
                             unsigned char packet[PMD_FS_PKT_MAX - 16U]);

/* Decode UTF-16LE modem FS path ("Z:\NVRAM\...") to ASCII and map drive letter.
 * Returns drive index: 0=protect1 (X:), 1=protect2 (Y:), 2=nvdata (Z:), 3=other (S:), -1=unknown. */
int pmd_fs_decode_path(const unsigned char *utf16, lk_u32 utf16_bytes,
                       char *ascii_out, lk_u32 ascii_cap);
int pmd_fs_map_drive(const char *mpath, char *rel_path, lk_u32 rel_cap);

/* Build MT6895 DPMAIF v3 MISC_AO_REMAP_BANK0..4 registers (8 words) from md_bank0_phy. */
void pmd_dpmaif_remap_words(lk_u64 md_bank0_phy, lk_u32 out[8]);

/* Little-endian helpers. */
static inline lk_u32 pmd_rd32(const unsigned char *p)
{
    return (lk_u32)p[0] | ((lk_u32)p[1] << 8) | ((lk_u32)p[2] << 16) | ((lk_u32)p[3] << 24);
}
static inline lk_u64 pmd_rd64(const unsigned char *p)
{
    return (lk_u64)pmd_rd32(p) | ((lk_u64)pmd_rd32(p + 4) << 32);
}
static inline void pmd_wr32(unsigned char *p, lk_u32 v)
{
    p[0] = (unsigned char)(v & 0xFFU);
    p[1] = (unsigned char)((v >> 8) & 0xFFU);
    p[2] = (unsigned char)((v >> 16) & 0xFFU);
    p[3] = (unsigned char)((v >> 24) & 0xFFU);
}

#endif
