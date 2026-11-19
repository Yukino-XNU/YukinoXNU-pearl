/* SPDX-License-Identifier: MIT */
#pragma once
#include <lk/types.h>
/* Read-only factory identity from the nvdata GPT partition.
 *
 * Android/vendor layout (verified on Pearl):
 *   /APCFG/APRDEB/WIFI     CFG_Wifi_File fixed header + TLV calibration
 *   /APCFG/APRDEB/BT_Addr  first six bytes are the controller BD_ADDR
 *
 * The extractor uses the existing bounded ext4 reader. It does not mount,
 * replay a journal, write, or print the raw identity. */
#define PEARL_NV_WIFI_MAX 8192U
#define PEARL_NV_BT_MAX 512U
struct pearl_nv_identity {
    unsigned char wifi_mac[6],bt_mac[6],country[2];
    unsigned wifi_valid,bt_valid,country_valid;
    unsigned wifi_bytes,bt_bytes,wifi_tags;
};
/* Pure parser, unit-testable without storage/IOKit. 0=at least one identity. */
int pearl_nv_identity_parse(const void *,unsigned,const void *,unsigned,
                            struct pearl_nv_identity *);
/* Boot-time reader. Idempotent and safe when nvdata is absent. */
int pearl_nv_probe(void);
const struct pearl_nv_identity *pearl_nv_identity(void);
/* Immutable blobs for the radio firmware paths. */
const void *pearl_nv_wifi_blob(unsigned *);
const void *pearl_nv_bt_blob(unsigned *);
