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
};
/* Bounded cold-owner diagnostic. Caller verifies exact firmware SHA256 and
 * owns CONN with WiFi/BGF off. This releases BGF again BEFORE WFSYS starts.
 * 0 = BGF and borrowed resources restored, report.error may describe a
 * controller failure; -1 = cleanup uncertain, retain CONN and do not start WiFi.
 * This is not an iOS Bluetooth controller or a pairing service. */
int pearl_bt_diagnose(const struct pearl_bt_io *,const struct pearl_bt_firmware *,struct pearl_bt_report *);
int pearl_bluetooth_probe(void *,int (*)(void *));
