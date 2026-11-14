#include <lk/device.h>
#include <lk/pearl_scp.h>
#include <assert.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

struct change {
    unsigned reserved, kind;
    unsigned char *send, *recv, *reg;
    unsigned edit;
};

static void be64(unsigned char *p, lk_u64 value)
{
    for (unsigned i = 0; i < 8; ++i) p[i] = (unsigned char)(value >> (56 - 8 * i));
}

static int edit(const struct lk_fdt_event *e, void *cookie)
{
    struct change *c = cookie;
    if (e->type == LK_FDT_NODE_BEGIN) {
        if (e->depth == 1) c->reserved = !strcmp(e->name, "reserved-memory");
        if (e->depth == 2) { c->kind = 0; c->send = c->recv = c->reg = NULL; }
    } else if (e->type == LK_FDT_PROPERTY && e->depth == 2) {
        if (!strcmp(e->name, "compatible")) {
            if (!strcmp((const char *)e->value, "mediatek,scp")) c->kind = 1;
            if (!strcmp((const char *)e->value, "mediatek,SCP-reserved")) c->kind = 2;
            if (!strcmp((const char *)e->value, "mediatek,reserve-memory-scp_share")) c->kind = 3;
        }
        if (!strcmp(e->name, "reg")) c->reg = (unsigned char *)e->value;
        if (!strcmp(e->name, "send_table")) c->send = (unsigned char *)e->value;
        if (!strcmp(e->name, "recv_table")) c->recv = (unsigned char *)e->value;
    } else if (e->type == LK_FDT_NODE_END && e->depth == 2) {
        if (c->kind == 2 && c->reserved && (c->edit & 1)) be64(c->reg, 0xbf400000);
        if (c->kind == 3 && c->reserved && (c->edit & 2)) be64(c->reg, 0x8f700000);
        if (c->kind == 1 && (c->edit & 4)) c->send[11] = 65; /* oversize first pin */
        if (c->kind == 1 && (c->edit & 8)) c->recv[3] = 64; /* invalid channel id */
    }
    return 0;
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    FILE *file = fopen(argv[1], "rb");
    assert(file && !fseek(file, 0, SEEK_END));
    long length = ftell(file);
    rewind(file);
    unsigned char *data = malloc(length), *copy = malloc(length);
    assert(data && copy && fread(data, 1, length, file) == (size_t)length);
    fclose(file);
    struct lk_fdt tree;
    struct pearl_scp_config c;
    assert(!lk_fdt_open(data, length, &tree));
    assert(!pearl_scp_config_read(&tree, &c));
    assert(c.firmware.base == 0xbf900000 && c.firmware.size == 0x500000);
    assert(c.shared.base == 0x8f000000 && c.shared.size == 0x6a2000);
    assert(c.secure_dump && c.send_count == 16 && c.recv_count == 17);
    assert(c.memory_bytes[0] == 0x300000 && c.memory_bytes[2] == 0x100000 && c.memory_bytes[9] == 0x1000);
    struct lk_memory_range block;
    assert(!pearl_scp_memory_block(&c, 2, &block) && block.base == 0x8f3ca700 && block.size == 0x100000);
    struct lk_memory_range window;
    assert(!pearl_scp_ram_window(&c, block, &window) && window.base == 0x8f3c8000 && window.size == 0x104000);
    assert(!pearl_scp_memory_block(&c, 9, &block) && block.base == 0x8f696700 && block.size == 0x1000);
    assert(!pearl_scp_ram_window(&c, block, &window) && window.base == 0x8f694000 && window.size == 0x4000);
    struct lk_memory_range before_window = window;
    assert(pearl_scp_ram_window(&c, (struct lk_memory_range){c.shared.base+c.shared.size-4,4}, &window));
    assert(!memcmp(&window, &before_window, sizeof(window))); /* rounding reaches beyond carveout */
    assert(pearl_scp_ram_window(&c, (struct lk_memory_range){UINT64_MAX-3,4}, &window));
    assert(pearl_scp_memory_block(&c, 6, &block));
    const struct pearl_scp_pin *p = pearl_scp_pin_find(&c, 1, 22);
    /* Independently established from the vendor RV55 pin allocation:
     * mbox1 sends occupy 8 words, then 10 + 6 receive words precede ready. */
    assert(p && p->slot == 24 && p->index == 12 && p->words == 1);
    p = pearl_scp_pin_find(&c, 0, 31);
    assert(p && p->slot == 16 && p->index == 8 && p->words == 7);
    p = pearl_scp_pin_find(&c, 1, 30);
    assert(p && p->slot == 34 && p->index == 17 && p->words == 2);
    p = pearl_scp_pin_find(&c, 1, 32);
    assert(p && p->slot == 36 && p->index == 18 && p->words == 7);
    assert(!pearl_scp_pin_find(&c, 1, 9));
    struct lk_memory_map map;
    assert(!lk_device_memory_discover(&tree, NULL, 0, &map));
    assert(!pearl_scp_config_owned(&map, &c));
    struct lk_memory_map alias = map;
    alias.usable_count = 1;
    alias.usable[0] = c.shared;
    assert(pearl_scp_config_owned(&alias, &c));
    alias = map;
    alias.reserved_count = 0;
    assert(pearl_scp_config_owned(&alias, &c));
    struct pearl_scp_config corrupt = c;
    unsigned ready = (unsigned)(pearl_scp_pin_find(&corrupt, 1, 22) - corrupt.recv);
    corrupt.recv[ready].slot = 16;
    corrupt.recv[ready].index = 2;
    assert(pearl_scp_config_valid(&corrupt));
    corrupt = c;
    corrupt.shared.base = UINT64_C(0xfffffffffffff000);
    assert(pearl_scp_config_valid(&corrupt));
    const lk_u32 boot_region[14] = {
        0xbf900000, 0x2000, 0xbf902000, 0x170600, 0xbfc00000, 0x962a0,
        0xbfc96400, 0x38, 0, 0x16fc70, 0, 0x1c700000, 0xb0000, 0,
    };
    lk_u32 region[14];
    memcpy(region, boot_region, sizeof(region));
    assert(!pearl_scp_region_owned(&c, region));
    region[6] = region[4];
    assert(pearl_scp_region_owned(&c, region));
    memcpy(region, boot_region, sizeof(region));
    region[4] = 0x50000000;
    assert(pearl_scp_region_owned(&c, region));
    region[4] = 0xffffff00;
    assert(pearl_scp_region_owned(&c, region));
    assert(pearl_scp_crc8("123456789", 9) == 0xa1); /* CRC-8/MAXIM golden vector */
    lk_u32 message[7];
    pearl_scp_sensor_ready(message);
    unsigned char *b = (unsigned char *)message;
    assert(!b[0] && !b[1] && b[2] == 4 && !b[3]);
    for (unsigned i = 5; i < 28; ++i) assert(!b[i]);
    uint32_t control[16], ack[2] = {0};
    const uint64_t batch[2] = {20000000, 0};
    assert(!pearl_scp_control(control, 1, 4, 1, batch, sizeof(batch)));
    b = (unsigned char *)control;
    assert(b[0] == 1 && b[1] == 4 && b[2] == 1 && b[3] == 16);
    assert(!memcmp(b + 8, batch, sizeof(batch)));
    for (unsigned i = 24; i < 64; ++i) assert(!b[i]);
    b = (unsigned char *)ack;
    b[0] = 1; b[1] = 4; b[2] = 1; b[4] = pearl_scp_crc8(b, 4);
    assert(!pearl_scp_ack(ack, 1, 4, 1));
    assert(pearl_scp_ack(ack, 2, 4, 1));
    b[4] ^= 1;
    assert(pearl_scp_ack(ack, 1, 4, 1));
    b[3] = 0xff; b[4] = pearl_scp_crc8(b, 4);
    assert(pearl_scp_ack(ack, 1, 4, 1) == -2);
    assert(pearl_scp_control(control, 1, 4, 1, batch, 57));
    /* Independent reference ABI from the vendor sensor_comm.h. In
     * particular, parent packing overrides the inner type's alignment. */
    struct vendor_share {
        uint8_t available_num;
        struct { uint8_t payload_type; uint32_t payload_base; }
            __attribute__((aligned(4))) base_info[4];
    } __attribute__((packed, aligned(4)));
    struct vendor_share vendor = {0};
    _Static_assert(sizeof(vendor) == 36, "vendor payload size");
    _Static_assert(__builtin_offsetof(struct vendor_share, base_info) == 1, "packed array begins at 1");
    _Static_assert(__builtin_offsetof(struct vendor_share, base_info[0].payload_base) == 5, "packed address begins at 5");
    vendor.available_num = 2;
    vendor.base_info[0].payload_type = 0;
    vendor.base_info[0].payload_base = 0x8f3ca700;
    vendor.base_info[1].payload_type = 2;
    vendor.base_info[1].payload_base = 0x8f696700;
    unsigned char encoded[36];
    const unsigned char types[4] = {0, 2, 0, 0};
    const uint32_t addresses[4] = {0x8f3ca700, 0x8f696700, 0, 0};
    assert(!pearl_scp_share_payload(encoded, 2, types, addresses));
    assert(!memcmp(encoded, &vendor, sizeof(vendor)));
    assert(!pearl_scp_control(control, 1, 0, 11, encoded, sizeof(encoded)));
    assert(!memcmp((unsigned char *)control + 8, &vendor, sizeof(vendor)));
    uint32_t old_wrong_layout[9] = {2, 0, 0x8f3ca700, 2, 0x8f696700, 0, 0, 0, 0};
    assert(memcmp(old_wrong_layout, &vendor, sizeof(vendor)));
    assert(pearl_scp_share_payload(encoded, 5, types, addresses));
    uint32_t ring[4] = {0, 36, (0x100000 - 16) / 36 * 36, 36};
    assert(!pearl_scp_ring_valid(ring, 0x100000, 36));
    ring[0] = ring[2] - 36; ring[1] = 0;
    assert(!pearl_scp_ring_valid(ring, 0x100000, 36)); /* valid wrap */
    ring[1] = 1;
    assert(pearl_scp_ring_valid(ring, 0x100000, 36));
    ring[1] = 0; ring[2] += 36;
    assert(pearl_scp_ring_valid(ring, 0x100000, 36));
    ring[2] -= 36; ring[3] = 40;
    assert(pearl_scp_ring_valid(ring, 0x100000, 36));
    corrupt = c; corrupt.memory_bytes[9] = 0x1000000;
    assert(pearl_scp_config_valid(&corrupt));
    for (unsigned flags = 1; flags <= 8; flags <<= 1) {
        memcpy(copy, data, length);
        assert(!lk_fdt_open(copy, length, &tree));
        struct change change = {.edit = flags};
        assert(!lk_fdt_visit(&tree, edit, &change));
        struct pearl_scp_config result, before;
        memset(&result, 0xa5, sizeof(result)); before = result;
        int status = pearl_scp_config_read(&tree, &result);
        if (flags <= 2) {
            assert(!status);
            assert(!lk_device_memory_discover(&tree, NULL, 0, &map));
            assert(!pearl_scp_config_owned(&map, &result));
            if (flags == 1) assert(result.firmware.base == 0xbf400000);
            else assert(result.shared.base == 0x8f700000);
        } else assert(status && !memcmp(&result, &before, sizeof(result)));
    }
    free(data); free(copy);
    puts("SCP: current FDT, dynamic carveouts, RV55 shared slot layout, RAM exclusions, boot-region ownership and CRC golden vector PASS");
    return 0;
}
