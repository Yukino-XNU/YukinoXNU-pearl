/* SPDX-License-Identifier: MIT */
#pragma once

#include <lk/fdt.h>
#include <lk/memory_map.h>

#define PEARL_SCP_MAILBOXES 5U
#define PEARL_SCP_MAX_PINS 32U
#define PEARL_SCP_TCM_BYTES 0x180000U
#define PEARL_SCP_CONFIG_VERSION 2U
#define PEARL_SCP_MEM_IDS 16U

struct pearl_scp_pin {
    lk_u32 id, mailbox, words, response;
    lk_u32 slot, index;
};

struct pearl_scp_config {
    lk_u32 version, tcm_bytes, secure_dump, send_count, recv_count;
    struct lk_memory_range firmware, shared;
    lk_u32 memory_bytes[PEARL_SCP_MEM_IDS];
    struct pearl_scp_pin send[PEARL_SCP_MAX_PINS];
    struct pearl_scp_pin recv[PEARL_SCP_MAX_PINS];
};

/* Resolve this boot's static SCP carveouts and 64-bit mailbox layout.
 * These functions never access hardware. Output is unchanged on failure. */
int pearl_scp_config_read(const struct lk_fdt *, struct pearl_scp_config *);
int pearl_scp_config_valid(const struct pearl_scp_config *);
int pearl_scp_config_owned(const struct lk_memory_map *, const struct pearl_scp_config *);
int pearl_scp_region_owned(const struct pearl_scp_config *, const lk_u32 region[14]);
const struct pearl_scp_pin *pearl_scp_pin_find(const struct pearl_scp_config *,
                                             int receive, unsigned id);
unsigned char pearl_scp_crc8(const void *, unsigned bytes);
/* sensor_comm_notify: seven words, CRC over the first four header bytes. */
void pearl_scp_sensor_ready(lk_u32 message[7]);
int pearl_scp_memory_block(const struct pearl_scp_config *, unsigned id,
                           struct lk_memory_range *);
int pearl_scp_control(lk_u32 message[16], unsigned sequence, unsigned type,
                      unsigned command, const void *payload, unsigned bytes);
int pearl_scp_ack(const lk_u32 message[2], unsigned sequence, unsigned type, unsigned command);
int pearl_scp_ring_valid(const lk_u32 header[4], lk_u64 allocation_bytes, unsigned item_bytes);
int pearl_scp_share_payload(unsigned char payload[36], unsigned count,
                            const unsigned char types[4], const lk_u32 addresses[4]);
int pearl_scp_ram_window(const struct pearl_scp_config *, struct lk_memory_range,
                         struct lk_memory_range *);
