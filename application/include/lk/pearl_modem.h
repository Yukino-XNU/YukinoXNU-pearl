/* SPDX-License-Identifier: MIT
 *
 * Pearl (MT6895 / MD gen98) LK->XNU modem handoff contract and kernel API.
 */
#ifndef LK_PEARL_MODEM_H
#define LK_PEARL_MODEM_H

#include <lk/fdt.h>
#include <lk/memory_map.h>
#include <lk/types.h>

#define PEARL_MODEM_MAX_MD_MEM   4U
#define PEARL_MODEM_INFO_MAX     64U

struct pearl_modem_range {
    lk_u64 base;
    lk_u64 size;
};

struct pearl_modem_config {
    struct pearl_modem_range tag;        /* mediatek,ccci_tag_mem */
    struct pearl_modem_range nc_smem;    /* mediatek,ap_md_nc_smem */
    struct pearl_modem_range c_smem;     /* mediatek,ap_md_c_smem */
    struct pearl_modem_range md_mem[PEARL_MODEM_MAX_MD_MEM];
    lk_u32 md_mem_count;
    lk_u32 ccif_sram_size;
    lk_u64 ccif_ap_base;
    lk_u64 ccif_md_base;
    lk_u64 dpmaif_ao_base;
    lk_u64 dpmaif_pd_base;
    lk_u64 dpmaif_md_misc_base;
    lk_u64 dpmaif_sram_base;
    lk_u64 l2sram_base;
    lk_u32 l2sram_size;
    lk_u32 dpmaif_ver;
    lk_u32 dpmaif_cap;
    lk_u32 md_generation;
    lk_u32 ap_plat_info;
    lk_u32 power_flow_config;
    lk_u32 epon_offset;
    lk_u32 ccb_cap_gear;
    lk_u32 md_enabled;
    lk_u32 modem_info_bytes;
    unsigned char modem_info[PEARL_MODEM_INFO_MAX];
};

int pearl_modem_config_read(const struct lk_fdt *tree, struct pearl_modem_config *out);
int pearl_modem_config_owned(const struct lk_memory_map *map, const struct pearl_modem_config *cfg);

/* Runtime XNU modem states. */
enum pearl_modem_state_id {
    PEARL_MD_OFF       = 0,
    PEARL_MD_BOOTING   = 1,
    PEARL_MD_HS1       = 2,
    PEARL_MD_HS2       = 3,
    PEARL_MD_READY     = 4,
    PEARL_MD_EXCEPTION = 5,
};

#ifdef __cplusplus
extern "C" {
#endif

/* Kernel entry points (implemented in xnu_modem.c / xnu_modem_dpmaif.c). */
void pearl_modem_init(void);
int  pearl_modem_start(void);
int  pearl_modem_get_state(void);
int  pearl_modem_at_online(void);
int  pearl_modem_mipc_online(void);

/* Synchronous bounded AT transaction (e.g. "AT+CPIN?\r"). Returns 0 on OK,
 * 1 on modem ERROR/+CME/+CMS, <0 on offline/timeout/overflow. */
int  pearl_modem_at_exec(const char *cmd, char *resp, unsigned resp_cap, unsigned timeout_ms);

/* Non-blocking AT mailbox (matches Apple/QMI bridge single-owner pattern). */
lk_u64 pearl_modem_at_submit(const char *cmd, lk_u32 timeout_ms);
int    pearl_modem_at_take(lk_u64 token, char *resp, lk_u32 cap, int *result);
void   pearl_modem_at_cancel(lk_u64 token);

/* Non-blocking MIPC mailbox (CCCI RX 216 / TX 217, CCIF Q5). */
lk_u64 pearl_modem_mipc_submit(const unsigned char *frame, lk_u32 len);
int    pearl_modem_mipc_take(lk_u64 token, unsigned char *frame, lk_u32 cap, lk_u32 *len);
int    pearl_modem_mipc_pop_event(unsigned char *frame, lk_u32 cap, lk_u32 *len);

/* MT6895 DPMAIF v3 native data-plane API (implemented in xnu_modem_dpmaif.c). */
typedef void (*pearl_dpmaif_rx_fn)(unsigned channel_id, const unsigned char *ip,
                                   unsigned length, unsigned ip_version);
int  pearl_dpmaif_init_hw(const struct pearl_modem_config *cfg, lk_u64 md_bank0_base);
int  pearl_dpmaif_tx(unsigned channel_id, const unsigned char *ip, unsigned length);
void pearl_dpmaif_poll(void);
void pearl_dpmaif_set_rx(pearl_dpmaif_rx_fn cb);
void pearl_dpmaif_stats(char *out, unsigned cap);

/* PEARL> USB CDC shell command handler ("modem <subcmd>"). */
void pearl_modem_shell(const char *args, void (*out_fn)(const char *));

#ifdef __cplusplus
}
#endif

#endif
