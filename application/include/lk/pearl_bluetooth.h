/* SPDX-License-Identifier: MIT */
#pragma once
#include <lk/types.h>
struct pearl_bt_io {
    void *context;
    int (*ready)(void *);
    int (*read)(void *,lk_u32,lk_u32 *);
    int (*write)(void *,lk_u32,lk_u32);
    void (*delay)(void *,unsigned);
    void (*progress)(void *,unsigned,int);
};
struct pearl_bt_firmware {const unsigned char *mcu,*bt;unsigned mcu_bytes,bt_bytes;};
struct pearl_bt_report {
    unsigned stage,bgf_ip,mcu_idle,fw_bytes,wmt,reset,version,ble_reports,restored;
    int error;unsigned hci_version,manufacturer,subversion,failed_address;
    unsigned failed_value,mcu_pc;
    unsigned wmt_off;
    unsigned address_set,address_match,live;
    unsigned char address[6];
};
struct pearl_bt_options {
    /* Canonical display order from Pearl BT_Addr, never a development MAC. */
    const unsigned char *factory_mac;
    unsigned retain,wifi_live;
};
int pearl_bt_run(const struct pearl_bt_io *,const struct pearl_bt_firmware *,
                 const struct pearl_bt_options *,struct pearl_bt_report *);
int pearl_bt_close(void);
int pearl_bt_reapply_address(void);
int pearl_bt_tx(const unsigned char *,unsigned);
int pearl_bt_rx(unsigned char *,unsigned,unsigned);
int pearl_bluetooth_live_start(void *,int (*)(void *));
int pearl_bluetooth_live_busy(void);
int pearl_bluetooth_transport_ready(void);
int pearl_bluetooth_enqueue(const unsigned char *,unsigned);
int pearl_bluetooth_bridge_start(void);
void pearl_bluetooth_bridge_rx(const unsigned char *,unsigned);
void pearl_bluetooth_bridge_status(void (*)(const char *));
/* Bounded cold-owner diagnostic. Caller verifies exact firmware SHA256 and
 * owns CONN with WiFi/BGF off. This releases BGF again BEFORE WFSYS starts.
 * 0 = BGF and borrowed resources restored, report.error may describe a
 * controller failure; -1 = cleanup uncertain, retain CONN and do not start WiFi.
 * This is not an iOS Bluetooth controller or a pairing service. */
int pearl_bt_diagnose(const struct pearl_bt_io *,const struct pearl_bt_firmware *,struct pearl_bt_report *);
int pearl_bluetooth_probe(void *,int (*)(void *));
