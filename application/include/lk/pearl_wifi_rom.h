/* SPDX-License-Identifier: MIT */
#pragma once
#include <lk/types.h>
/* SOC7 digital ROM-idle probe. Caller has staged/verified the pinned ROM,
 * owns CONN/WFSYS and keeps them powered until this function returns.
 * No HIF rings, N9 start, analog die, RF or calibration transactions. */
struct pearl_wifi_rom_io {
    void *context;
    int (*ready)(void *); /* live power, clocks, protection, IP; independent of CPU reset */
    int (*read)(void *,lk_u32,lk_u32 *);
    int (*write)(void *,lk_u32,lk_u32);
    void (*delay_us)(void *,unsigned);
    int (*checkpoint)(void *,const char *);
    /* Optional bounded operation while ROM is idle;0=success. Failure is
     * reported separately and still follows normal reset/config cleanup. */
    int (*on_idle)(void *);
    /* Live owner: after a successful on_idle, leave the CPU running and keep
     * the AP2WF/WMMCU register patches instead of restoring/resetting. */
    unsigned retain;
};
struct pearl_wifi_rom_result {
    unsigned released,ready,polls,reset_restored,config_restored;
    lk_u32 mailbox,rom_index,emi_remap;
    unsigned extension_called;
    int extension_status;
};
/* 1=ROM idle observed and reset/config restored;0=failed but restored;
 * -1=shutdown uncertain: retain WFSYS/CONN, do not force off or retry. */
int pearl_wifi_rom_probe(const struct pearl_wifi_rom_io *,lk_u64,
                         struct pearl_wifi_rom_result *);

struct pearl_wifi_fw_dump {
    lk_u32 state, print_bytes;
    char cause[128];
    char print_tail[192];
};
/* Read the live owner's WFSYS dump header and first tagged exception line. */
int pearl_wifi_fw_dump_read(struct pearl_wifi_fw_dump *);
