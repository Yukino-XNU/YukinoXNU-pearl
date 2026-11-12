/* SPDX-License-Identifier: MIT */
#pragma once
#include <lk/types.h>
/* SOC7 AXI host interface. observe is read-only. with_owner adds a bounded
 * LPCTL handshake only; neither programs DMA, rings, IRQs or the radio. */
struct pearl_wifi_hif_io {
    void *context;
    int (*ready)(void *);
    int (*read)(void *,lk_u32,lk_u32 *);
    int (*write_owner)(void *,lk_u32); /* LPCTL command only:1=set FW,2=clear FW */
    void (*delay_us)(void *,unsigned);
};
struct pearl_wifi_hif_report {
    lk_u32 lp_control,own_irq,own_irq_enable,sync;
    lk_u32 interrupt_status,interrupt_enable,global_config,pda_config;
    lk_u32 command_ring[4],download_ring[4],event_ring[4];
    lk_u32 failed_register;
    unsigned reads,driver_owned,dma_sampled,dma_idle,dma_disabled,rings_empty,can_configure;
    lk_u32 initial_owner,final_owner;
    unsigned owner_requested,owner_acquired,owner_restored,owner_polls;
};
/*0=valid observation (including FW-owned: only ON-domain CSRs sampled);
 * -1=gate/read failure. No HIF register is read while firmware owns it. */
int pearl_wifi_hif_observe(const struct pearl_wifi_hif_io *,struct pearl_wifi_hif_report *);
/* Acquire only when FW owns, observe, then restore the original owner while
 * ROM is still running. -2 means uncertain ownership: retain power/ROM. */
int pearl_wifi_hif_with_owner(const struct pearl_wifi_hif_io *,struct pearl_wifi_hif_report *);
