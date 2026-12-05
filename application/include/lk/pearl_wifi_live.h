/* SPDX-License-Identifier: MIT */
#pragma once
#include <lk/pearl_wifi_wfdma.h>
/* Persistent SOC7_0 N9/WFDMA owner used by the live IO80211 driver.
 *
 * Program host DMA0, configure and calibrate the PHY with board NVRAM,
 * copy the non-EMI N9 regions, send FW_START and wait for the WLAN ready bit.
 * Unlike the bounded probe, success keeps the rings enabled and the
 * firmware running so the runtime can submit
 * normal-space commands and receive scan/management frames.
 */
struct pearl_wfdma_live;
#define PEARL_WFDMA_LIVE_LAYOUT_SIZE 0x238000U
/* 1=ready, 0=start failed, -1=DMA cleanup uncertain. */
int pearl_wfdma_live_start(const struct pearl_wfdma_io *,lk_u64 dma_base,
                           lk_u32 dma_size,
                           const struct pearl_wfdma_dyn_region *,unsigned regions,
                           int use_soc7_dmashdl,struct pearl_wfdma_report *);
struct pearl_wfdma_live *pearl_wfdma_live_get(void);
/* Submit one normal-space packet to TX ring15. The owner chooses the slot.
 * Return 0 only after DMA consumes it. slot may be NULL. */
int pearl_wfdma_live_send(struct pearl_wfdma_live *,const void *,unsigned,
                          unsigned *slot);
/* TX0 cut-through payloads stay pinned until the matching RX3 MSDU report,
 * independently of the TX0 descriptor's DMA-done bit. -16 is backpressure. */
int pearl_wfdma_live_data(struct pearl_wfdma_live *,const void *,unsigned,int);
int pearl_wfdma_live_tx_complete(struct pearl_wfdma_live *,const void *,unsigned);
/* Copy one completed RX packet. Rings 0/1 carry data, 2 carries events and
 * management frames, and 3 carries TX completion notifications.
 * 1=packet copied, 0=no packet, <0=descriptor/DMA error. */
int pearl_wfdma_live_poll(struct pearl_wfdma_live *,void *,unsigned,
                          unsigned *bytes,unsigned *ring);
/* Read the persistent ready/sync register. */
int pearl_wfdma_live_sync(struct pearl_wfdma_live *,lk_u32 *);
struct pearl_wfdma_live_status {
    lk_u32 ownership,sync,global,tx_cidx,tx_didx;
    lk_u32 rx0_cidx,rx0_didx,rx1_cidx,rx1_didx,rx2_cidx,rx2_didx,rx3_cidx,rx3_didx;
};
int pearl_wfdma_live_status(struct pearl_wfdma_live *,struct pearl_wfdma_live_status *);
struct pearl_wfdma_dmashdl_status {
    lk_u32 packet_max,refill,page_status,group0,group15,quota0,quota15;
};
int pearl_wfdma_live_dmashdl_status(struct pearl_wfdma_live *,
                                   struct pearl_wfdma_dmashdl_status *);
#define PEARL_WIFI_MCU_GPR_LOG 0x18023608U
#define PEARL_WIFI_MCU_PC_LOG  0x18023610U
#define PEARL_WIFI_MCU_SAMPLES 3U
struct pearl_wfdma_mcu_status {
    lk_u32 pc[PEARL_WIFI_MCU_SAMPLES],gpr[PEARL_WIFI_MCU_SAMPLES];
};
int pearl_wfdma_live_mcu_status(struct pearl_wfdma_live *,struct pearl_wfdma_mcu_status *);
void pearl_wfdma_live_trace_begin(struct pearl_wfdma_live *);
/* A negative result retains the owner and forbids powering off WFSYS. */
int pearl_wfdma_live_stop(struct pearl_wfdma_live *);
