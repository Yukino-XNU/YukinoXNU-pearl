/* SPDX-License-Identifier: MIT */
#include <lk/pearl_scp.h>
#include <lk/memory.h>

static int equal(const char *a, const char *b)
{
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}

static lk_u32 be32(const unsigned char *p)
{
    return (lk_u32)p[0] << 24 | (lk_u32)p[1] << 16 | (lk_u32)p[2] << 8 | p[3];
}

static lk_u64 be64(const unsigned char *p)
{
    return (lk_u64)be32(p) << 32 | be32(p + 4);
}

static int text(const struct lk_fdt_event *e, const char *s)
{
    unsigned n = 0;
    while (s[n] && n < e->size && e->value[n] == (unsigned char)s[n]) ++n;
    return !s[n] && n + 1 == e->size && !e->value[n];
}

/* Hardware IRQ bits correspond to 64-bit slot starts. Send and receive
 * messages occupy the SAME 64-word window, sends first, rounded to pairs.
 * This matches rv/scp_wrapper_ipi.c, not the older CM4 mailbox protocol. */
static int layout(struct pearl_scp_config *c)
{
    unsigned used[PEARL_SCP_MAILBOXES] = {0};
    for (unsigned receive = 0; receive < 2; ++receive) {
        struct pearl_scp_pin *pins = receive ? c->recv : c->send;
        unsigned count = receive ? c->recv_count : c->send_count;
        if (!count || count > PEARL_SCP_MAX_PINS) return -1;
        for (unsigned i = 0; i < count; ++i) {
            struct pearl_scp_pin *p = &pins[i];
            if (p->mailbox >= PEARL_SCP_MAILBOXES || !p->words || p->words > 64 ||
                p->id >= 64 || p->response > 1 || (!receive && p->response) ||
                (i && p->mailbox < pins[i - 1].mailbox)) return -1;
            for (unsigned j = 0; j < i; ++j)
                if (p->id == pins[j].id) return -1;
            unsigned words = (p->words + 1) & ~1U;
            if (used[p->mailbox] + words > 64) return -1;
            p->slot = used[p->mailbox];
            p->index = p->slot / 2;
            used[p->mailbox] += words;
        }
    }
    return 0;
}

struct node {
    const unsigned char *reg, *send, *recv, *memory;
    unsigned bytes, send_bytes, recv_bytes, memory_bytes, kind, seen, enabled, reserved;
    unsigned tcm_bytes, secure_dump, secure_bytes;
};

struct discovery {
    struct node node[3];
    struct pearl_scp_config config;
    unsigned root_cells, firmware, shared, scp;
};

static int pins(const unsigned char *data, unsigned bytes, struct pearl_scp_pin *p,
                unsigned *count, unsigned stride)
{
    if (!bytes || bytes % (stride * 4) || bytes / (stride * 4) > PEARL_SCP_MAX_PINS)
        return -1;
    *count = bytes / (stride * 4);
    for (unsigned i = 0; i < *count; ++i) {
        const unsigned char *v = data + i * stride * 4;
        p[i].id = be32(v);
        p[i].mailbox = be32(v + 4);
        p[i].words = be32(v + 8);
        p[i].response = stride == 4 ? be32(v + 12) : 0;
    }
    return 0;
}

static int visit(const struct lk_fdt_event *e, void *cookie)
{
    struct discovery *s = cookie;
    if (e->depth > 2) return 0;
    struct node *n = &s->node[e->depth];
    if (e->type == LK_FDT_NODE_BEGIN) {
        *n = (struct node){.enabled = 1};
        n->reserved = e->depth == 1 && equal(e->name, "reserved-memory");
    } else if (e->type == LK_FDT_PROPERTY) {
        if (!e->depth && (equal(e->name, "#address-cells") || equal(e->name, "#size-cells"))) {
            unsigned bit = equal(e->name, "#address-cells") ? 1 : 2;
            if (s->root_cells & bit || e->size != 4 || be32(e->value) != 2) return -1;
            s->root_cells |= bit;
        } else if (equal(e->name, "compatible")) {
            if (n->seen & 1) return -1;
            n->seen |= 1;
            if (text(e, "mediatek,scp")) n->kind = 1;
            if (text(e, "mediatek,SCP-reserved")) n->kind = 2;
            if (text(e, "mediatek,reserve-memory-scp_share")) n->kind = 3;
        } else if (equal(e->name, "status")) {
            if (n->seen & 2) return -1;
            n->seen |= 2;
            n->enabled = text(e, "okay") || text(e, "ok");
        } else if (equal(e->name, "reg")) {
            if (n->seen & 4) return -1;
            n->seen |= 4;
            n->reg = e->value;
            n->bytes = e->size;
        } else if (equal(e->name, "no-map")) {
            if (n->seen & 8 || e->size) return -1;
            n->seen |= 8;
        } else if (n->reserved && (equal(e->name, "#address-cells") || equal(e->name, "#size-cells"))) {
            if (e->size != 4 || be32(e->value) != 2) return -1;
        } else if (n->reserved && equal(e->name, "ranges")) {
            if (e->size) return -1;
        } else if (e->depth == 2 && !s->node[1].reserved) {
            /* Properties can precede compatible in an otherwise valid FDT. */
            if (equal(e->name, "send_table")) {
                if (n->seen & 16) return -1;
                n->seen |= 16;
                n->send = e->value;
                n->send_bytes = e->size;
            }
            if (equal(e->name, "recv_table")) {
                if (n->seen & 32) return -1;
                n->seen |= 32;
                n->recv = e->value;
                n->recv_bytes = e->size;
            }
            if (equal(e->name, "secure_dump")) {
                if (n->seen & 64 || (!text(e, "enable") && !text(e, "disable"))) return -1;
                n->seen |= 64;
                n->secure_dump = text(e, "enable");
            }
            if (equal(e->name, "scp_sramSize")) {
                if (n->seen & 128 || e->size != 4) return -1;
                n->seen |= 128;
                n->tcm_bytes = be32(e->value);
            }
            if (equal(e->name, "scp_mem_tbl")) {
                if (n->seen & 256) return -1;
                n->seen |= 256;
                n->memory = e->value;
                n->memory_bytes = e->size;
            }
            if (equal(e->name, "secure_dump_size")) {
                if (n->seen & 512 || e->size != 4) return -1;
                n->seen |= 512;
                n->secure_bytes = be32(e->value);
            }
        }
    } else if (e->type == LK_FDT_NODE_END && n->enabled) {
        if (e->depth == 2 && n->kind == 1) {
            if (s->scp++ || (n->seen & 1012) != 1012 || n->bytes < 16 ||
                be64(n->reg) != 0x1c400000 || be64(n->reg + 8) != PEARL_SCP_TCM_BYTES)
                return -1;
            s->config.tcm_bytes = n->tcm_bytes;
            s->config.secure_dump = n->secure_dump;
            if (pins(n->send, n->send_bytes, s->config.send, &s->config.send_count, 3) ||
                pins(n->recv, n->recv_bytes, s->config.recv, &s->config.recv_count, 4)) return -1;
            if (!n->memory_bytes || n->memory_bytes % 8 || n->memory_bytes > PEARL_SCP_MEM_IDS * 8)
                return -1;
            unsigned seen = 0;
            for (unsigned at = 0; at < n->memory_bytes; at += 8) {
                unsigned id = be32(n->memory + at), size = be32(n->memory + at + 4);
                if (id >= PEARL_SCP_MEM_IDS || seen & (1U << id)) return -1;
                seen |= 1U << id;
                s->config.memory_bytes[id] = size;
            }
            if (n->secure_dump) s->config.memory_bytes[0] = n->secure_bytes;
        }
        if (e->depth == 2 && s->node[1].reserved && n->kind >= 2) {
            if ((n->seen & 12) != 12 || n->bytes != 16) return -1;
            struct lk_memory_range r = {be64(n->reg), be64(n->reg + 8)};
            if (n->kind == 2) {
                if (s->firmware++) return -1;
                s->config.firmware = r;
            } else {
                if (s->shared++) return -1;
                s->config.shared = r;
            }
        }
    }
    return 0;
}

const struct pearl_scp_pin *pearl_scp_pin_find(const struct pearl_scp_config *c,
                                             int receive, unsigned id)
{
    if (!c) return 0;
    unsigned count = receive ? c->recv_count : c->send_count;
    if (count > PEARL_SCP_MAX_PINS) return 0;
    const struct pearl_scp_pin *pins = receive ? c->recv : c->send;
    for (unsigned i = 0; i < count; ++i)
        if (pins[i].id == id) return &pins[i];
    return 0;
}

int pearl_scp_config_valid(const struct pearl_scp_config *c)
{
    if (!c || c->version != PEARL_SCP_CONFIG_VERSION ||
        c->tcm_bytes != PEARL_SCP_TCM_BYTES || c->secure_dump > 1 ||
        c->firmware.base < 0x40000000 || c->firmware.base >= 0x100000000ULL ||
        c->firmware.size < PEARL_SCP_TCM_BYTES || c->firmware.size > 0x1000000 ||
        c->firmware.size > 0x100000000ULL - c->firmware.base ||
        c->shared.base < 0x40000000 || c->shared.base >= 0xa0000000 ||
        c->shared.size < 0x600000 || c->shared.size > 0x1000000 ||
        c->shared.size > 0xa0000000ULL - c->shared.base ||
        ((c->firmware.base | c->firmware.size | c->shared.base | c->shared.size) & 4095) ||
        (c->shared.base < c->firmware.base + c->firmware.size &&
         c->firmware.base < c->shared.base + c->shared.size)) return -1;
    lk_u64 sum = 0;
    for (unsigned i = 0; i < PEARL_SCP_MEM_IDS; ++i) sum += c->memory_bytes[i];
    if (sum > c->shared.size || c->memory_bytes[2] < 4096 || c->memory_bytes[9] < 4096 ||
        (c->secure_dump && c->memory_bytes[0] < 0x300000)) return -1;
    struct pearl_scp_config checked = *c;
    if (layout(&checked)) return -1;
    for (unsigned receive = 0; receive < 2; ++receive) {
        const struct pearl_scp_pin *a = receive ? c->recv : c->send;
        const struct pearl_scp_pin *b = receive ? checked.recv : checked.send;
        unsigned count = receive ? c->recv_count : c->send_count;
        for (unsigned i = 0; i < count; ++i)
            if (a[i].slot != b[i].slot || a[i].index != b[i].index) return -1;
    }
    const struct pearl_scp_pin *ready = pearl_scp_pin_find(c, 1, 22);
    const struct pearl_scp_pin *tx = pearl_scp_pin_find(c, 0, 31);
    const struct pearl_scp_pin *rx = pearl_scp_pin_find(c, 1, 32);
    const struct pearl_scp_pin *ctrl = pearl_scp_pin_find(c, 0, 29);
    const struct pearl_scp_pin *ack = pearl_scp_pin_find(c, 1, 30);
    if (!ready || ready->mailbox != 1 || ready->words != 1 || ready->response ||
        !tx || tx->mailbox != 4 || tx->words != 7 ||
        !rx || rx->mailbox != 4 || rx->words != 7 || rx->response ||
        !ctrl || ctrl->mailbox != 4 || ctrl->words != 16 ||
        !ack || ack->mailbox != 4 || ack->words != 2 || ack->response) return -1;
    return 0;
}

int pearl_scp_config_read(const struct lk_fdt *tree, struct pearl_scp_config *out)
{
    if (!tree || !out) return -1;
    struct discovery s = {0};
    s.config.version = PEARL_SCP_CONFIG_VERSION;
    if (lk_fdt_visit(tree, visit, &s) || s.root_cells != 3 ||
        s.scp != 1 || s.firmware != 1 || s.shared != 1 ||
        layout(&s.config) || pearl_scp_config_valid(&s.config)) return -1;
    *out = s.config;
    return 0;
}

int pearl_scp_config_owned(const struct lk_memory_map *map, const struct pearl_scp_config *c)
{
    if (!map || pearl_scp_config_valid(c) || map->bank_count > LK_MEMORY_MAX_BANKS ||
        map->reserved_count > LK_MEMORY_MAX_RESERVED || map->usable_count > LK_MEMORY_MAX_USABLE)
        return -1;
    const struct lk_memory_range *ranges[] = {&c->firmware, &c->shared};
    for (unsigned n = 0; n < 2; ++n) {
        unsigned bank = 0, reserved = 0;
        const struct lk_memory_range *r = ranges[n];
        for (unsigned i = 0; i < map->bank_count; ++i)
            bank |= lk_memory_range_contains(&map->banks[i], r);
        for (unsigned i = 0; i < map->reserved_count; ++i)
            reserved |= lk_memory_range_contains(&map->reserved[i], r);
        if (!bank || !reserved) return -1;
        for (unsigned i = 0; i < map->usable_count; ++i) {
            const struct lk_memory_range *u = &map->usable[i];
            if (!u->size || u->size > ~(lk_u64)0 - u->base ||
                (r->base < u->base + u->size && u->base < r->base + r->size)) return -1;
        }
    }
    return 0;
}

int pearl_scp_region_owned(const struct pearl_scp_config *c, const lk_u32 region[14])
{
    if (!region || pearl_scp_config_valid(c) || region[7] != 14 * sizeof(lk_u32) ||
        !region[1] || region[1] > 0x10000 || !region[3] || region[3] > PEARL_SCP_TCM_BYTES ||
        !region[5] || region[5] > 0x100000) return -1;
    const struct lk_memory_range ranges[] = {
        {region[0] & ~7U, region[1]}, {region[2], region[3]},
        {region[4], region[5]}, {region[6], region[5]},
    };
    for (unsigned i = 0; i < 4; ++i)
        if (!lk_memory_range_contains(&c->firmware, &ranges[i])) return -1;
    /* The active image and its backup must be distinct RAM, not aliases. */
    if (ranges[2].base < ranges[3].base + ranges[3].size &&
        ranges[3].base < ranges[2].base + ranges[2].size) return -1;
    return 0;
}

unsigned char pearl_scp_crc8(const void *buffer, unsigned bytes)
{
    const unsigned char *p = buffer;
    unsigned char crc = 0;
    for (unsigned i = 0; i < bytes; ++i) {
        crc ^= p[i];
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ ((crc & 1) ? 0x8c : 0);
    }
    return crc;
}

void pearl_scp_sensor_ready(lk_u32 message[7])
{
    unsigned char *p = (unsigned char *)message;
    memset(message, 0, 28);
    p[2] = 4; /* SENS_COMM_NOTIFY_READY_CMD, SENSOR_TYPE_INVALID = 0. */
    p[4] = pearl_scp_crc8(p, 4);
}

int pearl_scp_memory_block(const struct pearl_scp_config *c, unsigned id,
                           struct lk_memory_range *out)
{
    if (!out || id >= PEARL_SCP_MEM_IDS || pearl_scp_config_valid(c) || !c->memory_bytes[id])
        return -1;
    lk_u64 base = c->shared.base;
    for (unsigned i = 0; i < id; ++i) base += c->memory_bytes[i];
    struct lk_memory_range r = {base, c->memory_bytes[id]};
    if (!lk_memory_range_contains(&c->shared, &r)) return -1;
    *out = r;
    return 0;
}

int pearl_scp_control(lk_u32 message[16], unsigned sequence, unsigned type,
                      unsigned command, const void *payload, unsigned bytes)
{
    if (!message || sequence > 255 || type > 255 || command > 12 || bytes > 56 ||
        (bytes && !payload)) return -1;
    memset(message, 0, 64);
    unsigned char *b = (unsigned char *)message;
    b[0] = (unsigned char)sequence;
    b[1] = (unsigned char)type;
    b[2] = (unsigned char)command;
    b[3] = (unsigned char)bytes;
    b[4] = pearl_scp_crc8(b, 4);
    if (bytes) memcpy(b + 8, payload, bytes);
    return 0;
}

int pearl_scp_ack(const lk_u32 message[2], unsigned sequence, unsigned type, unsigned command)
{
    if (!message || sequence > 255 || type > 255 || command > 12) return -1;
    const unsigned char *b = (const unsigned char *)message;
    if (b[4] != pearl_scp_crc8(b, 4) || b[0] != sequence || b[1] != type || b[2] != command)
        return -1;
    return b[3] & 0x80 ? -2 : 0;
}

int pearl_scp_ring_valid(const lk_u32 header[4], lk_u64 allocation_bytes, unsigned item_bytes)
{
    if (!header || !item_bytes || allocation_bytes < 16 + item_bytes ||
        allocation_bytes > 0x1000000 || header[3] != item_bytes ||
        header[2] != (allocation_bytes - 16) / item_bytes * item_bytes ||
        !header[2] || header[0] >= header[2] || header[1] >= header[2] ||
        header[0] % item_bytes || header[1] % item_bytes) return -1;
    return 0;
}

int pearl_scp_share_payload(unsigned char payload[36], unsigned count,
                            const unsigned char types[4], const lk_u32 addresses[4])
{
    if (!payload || !count || count > 4 || !types || !addresses) return -1;
    for (unsigned i = 0; i < count; ++i) {
        if (types[i] >= 6 || !addresses[i] || addresses[i] & 3) return -1;
        for (unsigned j = 0; j < i; ++j)
            if (types[i] == types[j]) return -1;
    }
    memset(payload, 0, 36);
    payload[0] = (unsigned char)count;
    /* The OUTER packed structure puts base_info at byte 1. Each inner
     * entry is eight bytes with its u32 address at +4, hence 5 + 8*i.
     * The enclosing four-byte alignment rounds its total size to 36. */
    for (unsigned i = 0; i < count; ++i) {
        payload[1 + i * 8] = types[i];
        for (unsigned byte = 0; byte < 4; ++byte)
            payload[5 + i * 8 + byte] = (unsigned char)(addresses[i] >> (byte * 8));
    }
    return 0;
}

int pearl_scp_ram_window(const struct pearl_scp_config *c, struct lk_memory_range block,
                         struct lk_memory_range *out)
{
    if (!out || pearl_scp_config_valid(c) || !lk_memory_range_contains(&c->shared, &block))
        return -1;
    /* XNU arm64 uses 16 KiB pages. Rounded mappings must remain inside
     * the SCP carveout, including the extra bytes before/after each queue. */
    lk_u64 begin = block.base & ~16383ULL;
    lk_u64 end = (block.base + block.size + 16383) & ~16383ULL;
    struct lk_memory_range window = {begin, end - begin};
    if (!lk_memory_range_contains(&c->shared, &window)) return -1;
    *out = window;
    return 0;
}
