/* SPDX-License-Identifier: MIT */
#pragma once
#include <lk/pearl_wifi_wfdma.h>
/* Persistent SOC7_0 N9/WFDMA owner used by the live IO80211 driver.
 *
 * Bring-up sequence is the validated stage-11 one: program host DMA0,
 * copy the non-EMI N9 regions through the AP2WF dyn window, send FW_START
 * and wait for the WLAN ready bit.  Unlike the bounded probe, success keeps
 * the rings enabled and the firmware running so the runtime can submit
 * normal-space commands and receive scan/management frames.
 */
struct pearl_wfdma_live;
int pearl_wfdma_live_start(const struct pearl_wfdma_io *,lk_u64 dma_base,
                           lk_u32 dma_size,
                           const struct pearl_wfdma_dyn_region *,unsigned regions,
                           struct pearl_wfdma_report *);
struct pearl_wfdma_live *pearl_wfdma_live_get(void);
/* Submit one normal-space packet to TX ring15. The owner chooses the slot.
 * Return 0 only after DMA consumes it. slot may be NULL. */
int pearl_wfdma_live_send(struct pearl_wfdma_live *,const void *,unsigned,
                          unsigned *slot);
/* Copy one completed RX packet. ring=0 data, ring=2 event.
 * 1=packet copied, 0=no packet, <0=descriptor/DMA error. */
int pearl_wfdma_live_poll(struct pearl_wfdma_live *,void *,unsigned,
                          unsigned *bytes,unsigned *ring);
/* Read the persistent ready/sync register. */
int pearl_wfdma_live_sync(struct pearl_wfdma_live *,lk_u32 *);
struct pearl_wfdma_live_status {
    lk_u32 ownership,sync,global,tx_cidx,tx_didx;
    lk_u32 rx0_cidx,rx0_didx,rx2_cidx,rx2_didx;
};
int pearl_wfdma_live_status(struct pearl_wfdma_live *,struct pearl_wfdma_live_status *);
void pearl_wfdma_live_trace_begin(struct pearl_wfdma_live *);
void pearl_wfdma_live_stop(struct pearl_wfdma_live *);
