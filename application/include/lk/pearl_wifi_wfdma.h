/* SPDX-License-Identifier: MIT */
#pragma once
#include <lk/types.h>
/* SOC7_0 host WFDMA bring-up for the N9 firmware handoff.
 * Contract: gen4m asicConnac2xWpdmaConfig/halWpdmaInitRing,
 * soc7_0SetRxRingHwAddr, downloadImgByDynMemMap and
 * wlanRamCodeDynMemMapSendComplete. Ring/descriptor memory comes from the
 * current-boot reserved WLAN DMA range; no physical constant is compiled in.
 * Only TX ring15 (CMD), RX ring2 (EVT) and the AP2WF dyn window are used. */
#define PEARL_WFDMA_LAYOUT_SIZE 0x12000U
#define PEARL_WFDMA_TX_RING_SIZE 512U
#define PEARL_WFDMA_RX_RING_SIZE 16U
#define PEARL_WFDMA_RX_BUFFER_SIZE 3840U
/* SOC7_0: CONN_INFRA_CFG_AP2WF_BUS_ADDR 0x7C500000 maps through the AXI
 * static table to AP 0x18500000 (SOC7_REMAP0_BASE), not 0x18050000. */
#define PEARL_WFDMA_DYN_WINDOW 0x18500000U
#define PEARL_WFDMA_DYN_LIMIT 0x8000U
#define PEARL_WFDMA_MAX_DYN_REGIONS 8U
struct pearl_wfdma_dyn_region {
    const unsigned char *data;
    lk_u32 address,size;
};
struct pearl_wfdma_io {
    void *context;
    int (*ready)(void *);
    int (*read32)(void *,lk_u32,lk_u32 *);
    int (*write32)(void *,lk_u32,lk_u32);
    int (*read_dma)(void *,lk_u32,lk_u32 *);
    int (*write_dma)(void *,lk_u32,lk_u32);
    int (*set_remap)(void *,lk_u32);
    void (*delay_us)(void *,unsigned);
    int (*checkpoint)(void *,const char *);
};
struct pearl_wfdma_report {
    lk_u32 global_config,interrupt_enable,interrupt_status;
    lk_u32 tx_base,tx_count,tx_cidx,tx_didx;
    lk_u32 rx_base,rx_count,rx_cidx,rx_didx;
    lk_u32 ready,polls,ready_value,event_header[8],failed_register;
    unsigned dma_enabled,cmd_sent,tx_done,event_seen,restored;
    /* AP2WF dyn-window diagnostics: the shipping path is write-only, so a
     * readback failure or mismatch never aborts the copy. */
    lk_u32 dyn_region,dyn_offset,dyn_expected,dyn_actual;
    unsigned dyn_read_failed,dyn_mismatch,event_match;
    lk_u32 rx_event[16][4];unsigned rx_event_count;
    /* INIT_EVENT_ID_CMD_RESULT (EID 1) diagnostics. */
    lk_u32 cmd_status,cmd_cid,cmd_seq;unsigned cmd_result_seen;
    /* Post-ready normal-space query (CMD_ID_GET_NIC_CAPABILITY) response.
     * After FW start the command ring uses ENUM_CMD_ID, not ENUM_INIT_CMD_ID. */
    lk_u32 query_seq,query_eid,query_payload0,query_payload1;unsigned query_seen;
    /* Stage 11: one normal-space SCAN_REQ and the matching RX event. */
    lk_u32 scan_seq,scan_event[8];unsigned scan_sent,scan_done,scan_event_seen;
    unsigned nvram_fragments,basic_config,bss_info,bss_active;
    /* Live PHY_ACTION stages: 1/2=config submitted/acknowledged,
     * 3/4=calibration submitted/acknowledged. Status 0xff means no reply. */
    unsigned phy_stage,phy_event,phy_status;
};
/* Programs host DMA0, copies the plain non-EMI N9 regions through the AP2WF
 * dyn window, sends INIT_CMD_ID_DYN_MEM_MAP_FW_FINISH and waits for the WLAN
 * ready bit. DMA is disabled and all touched registers restored on every
 * return path. 1=ready, 0=failure fully restored, -1=restore uncertain. */
int pearl_wfdma_start_n9(const struct pearl_wfdma_io *,lk_u64 dma_base,
                         lk_u32 dma_size,
                         const struct pearl_wfdma_dyn_region *,unsigned regions,
                         struct pearl_wfdma_report *);
/* Stage 11: start N9, send one normal-space SCAN_REQ and wait for its RX
 * event.  No iOS network state is published; DMA is restored on return. */
int pearl_wfdma_scan_test(const struct pearl_wfdma_io *,lk_u64 dma_base,
                          lk_u32 dma_size,
                          const struct pearl_wfdma_dyn_region *,unsigned regions,
                          struct pearl_wfdma_report *);
/* Ring/DMA-enable readback only: no command, no dyn window, no ready poll. */
int pearl_wfdma_ring_test(const struct pearl_wfdma_io *,lk_u64 dma_base,
                          lk_u32 dma_size,struct pearl_wfdma_report *);
