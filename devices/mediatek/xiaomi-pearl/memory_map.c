#include <lk/device.h>
#include <lk/endian.h>
#include <lk/memory.h>

/* pearl's live FDT uses two address cells and two size cells at the root.
 * Only static memory/reserved-memory reg tuples are accepted; dynamic
 * reserved-memory sizing is not part of this product's boot contract. */

static lk_u32 be32(const unsigned char *p)
{
    return ((lk_u32)p[0] << 24) | ((lk_u32)p[1] << 16) | ((lk_u32)p[2] << 8) | p[3];
}

static int equal(const char *a, const char *b)
{
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}

static int text(const struct lk_fdt_event *event, const char *expected)
{
    lk_u32 i = 0;
    while (expected[i] && i < event->size && event->value[i] == (unsigned char)expected[i]) ++i;
    return !expected[i] && i + 1 == event->size && !event->value[i];
}

static lk_u64 cells(const unsigned char *p, lk_u32 count)
{
    return count == 2 ? ((lk_u64)be32(p) << 32) | be32(p + 4) : be32(p);
}

struct node {
    const unsigned char *reg;
    lk_u32 reg_size;
    lk_u32 address_cells, size_cells;
    int memory, enabled, container;
    int seen_reg, seen_status, seen_type, seen_address, seen_size, seen_ranges;
};

struct discovery {
    struct lk_memory_map *map;
    struct node nodes[3];
    lk_u32 address_cells, size_cells;
    lk_u32 seen_cells;
};

static int add_tuples(struct discovery *state, const struct node *node, int memory)
{
    lk_u32 stride = (node->address_cells + node->size_cells) * 4;
    if (!node->reg || !node->reg_size || node->reg_size % stride) return -1;
    for (lk_u32 at = 0; at < node->reg_size; at += stride) {
        lk_u64 base = cells(node->reg + at, node->address_cells);
        lk_u64 size = cells(node->reg + at + node->address_cells * 4, node->size_cells);
        int status = memory ? lk_memory_add_range(state->map->banks, &state->map->bank_count,
                                  LK_MEMORY_MAX_BANKS, base, size) :
                              lk_memory_add_range(state->map->reserved, &state->map->reserved_count,
                                  LK_MEMORY_MAX_RESERVED, base, size);
        if (status) return status;
    }
    return 0;
}

static int collect(const struct lk_fdt_event *event, void *context)
{
    struct discovery *state = context;
    if (event->depth > 2) return 0;
    struct node *node = &state->nodes[event->depth];

    if (event->type == LK_FDT_NODE_BEGIN) {
        *node = (struct node){.enabled = 1};
        if (event->depth) {
            node->address_cells = state->nodes[event->depth - 1].address_cells;
            node->size_cells = state->nodes[event->depth - 1].size_cells;
        } else {
            node->address_cells = state->address_cells;
            node->size_cells = state->size_cells;
        }
        if (event->depth == 1 && equal(event->name, "reserved-memory")) node->container = 1;
    } else if (event->type == LK_FDT_PROPERTY) {
        if (!event->depth) {
            int address = equal(event->name, "#address-cells");
            if (address || equal(event->name, "#size-cells")) {
                lk_u32 bit = address ? 1U : 2U;
                if ((state->seen_cells & bit) || event->size != 4) return -1;
                state->seen_cells |= bit;
                lk_u32 count = be32(event->value);
                if (count < 1 || count > 2) return -3;
                if (address) state->address_cells = count;
                else state->size_cells = count;
                state->nodes[0].address_cells = state->address_cells;
                state->nodes[0].size_cells = state->size_cells;
            }
            return 0;
        }
        if (event->depth == 2 && !state->nodes[1].container) return 0;
        if (equal(event->name, "#address-cells") || equal(event->name, "#size-cells")) {
            /* Only reserved-memory declares the cells this product consumes.
             * Every other node may legally use #size-cells = <0> (cpus,
             * regulators, gpio...), and refusing those aborts the scan before
             * the memory node is even reached. */
            if (event->depth != 1 || !node->container) return 0;
            int address = equal(event->name, "#address-cells");
            if ((address ? node->seen_address : node->seen_size) || event->size != 4) return -1;
            lk_u32 count = be32(event->value);
            if (count < 1 || count > 2) return -3;
            if (address) { node->address_cells = count; node->seen_address = 1; }
            else { node->size_cells = count; node->seen_size = 1; }
        } else if (equal(event->name, "device_type")) {
            if (node->seen_type) return -1;
            node->seen_type = 1;
            node->memory = text(event, "memory");
        } else if (equal(event->name, "status")) {
            if (node->seen_status) return -1;
            node->seen_status = 1;
            node->enabled = text(event, "okay") || text(event, "ok");
        } else if (equal(event->name, "reg")) {
            if (node->seen_reg) return -1;
            node->seen_reg = 1;
            node->reg = event->value;
            node->reg_size = event->size;
        } else if (event->depth == 1 && node->container && equal(event->name, "ranges")) {
            if (node->seen_ranges) return -1;
            node->seen_ranges = 1;
            if (event->size) return -3;
        } else if (event->depth == 2 && state->nodes[1].container &&
                   (equal(event->name, "size") || equal(event->name, "alloc-ranges"))) {
            /* Dynamic reservations are sized at runtime and carry no static
             * reg; drop this node instead of refusing the whole FDT. */
            node->enabled = 0;
        }
    } else if (event->type == LK_FDT_NODE_END) {
        if (event->depth == 2 && state->nodes[1].container) {
            if (node->enabled && node->reg) {
                int status = add_tuples(state, node, 0);
                if (status) return status;
            }
        } else if (event->depth == 1 && node->memory && node->enabled) {
            int status = add_tuples(state, node, 1);
            if (status) return status;
        }
    }
    return 0;
}

int lk_device_memory_discover(const struct lk_fdt *tree,
                              const struct lk_memory_range *extra, lk_u32 extra_count,
                              struct lk_memory_map *map)
{
    if (!map) return -1;
    memset(map, 0, sizeof(*map));
    if (!tree || (extra_count && !extra)) return -1;
    struct discovery state = {.map = map, .address_cells = 2, .size_cells = 2};
    state.nodes[0].address_cells = 2;
    state.nodes[0].size_cells = 2;
    int status = lk_fdt_visit(tree, collect, &state);
    if (status) return status;
    if (!map->bank_count) return -1;
    for (lk_u32 i = 0; i < tree->reserve_count; ++i) {
        lk_u64 base, size;
        if (lk_fdt_reservation(tree, i, &base, &size) ||
            lk_memory_add_range(map->reserved, &map->reserved_count,
                                 LK_MEMORY_MAX_RESERVED, base, size)) return -1;
    }
    for (lk_u32 i = 0; i < extra_count; ++i) {
        if (lk_memory_add_range(map->reserved, &map->reserved_count,
                                 LK_MEMORY_MAX_RESERVED, extra[i].base, extra[i].size)) return -1;
    }
    return lk_memory_finalize(map);
}

#ifdef LK_DIAGNOSTIC_RAMOOPS
/* pearl's live FDT publishes mblock-10-pstore at 0x48090000 + 0xe0000 and the
 * stock cmdline selects console_size=0x40000, pmsg_size=0x10000. With the
 * kernel's default 0x1000 record zones and no ftrace zone, the console zone
 * starts at 0x48090000 + 0xe0000 - 0x40000 - 0x10000 = 0x48120000.
 * These values are device-specific and stay out of the generic logger.
 */
struct persistent_discovery {
    int reserved, target, found, compatible, reg, no_map;
    lk_u32 words[4];
};

static int persistent_name(const char *name)
{
    const char suffix[] = "-pstore";
    lk_u32 length = 0;
    while (name[length]) ++length;
    if (length < sizeof(suffix) - 1) return 0;
    for (lk_u32 i = 0; i < sizeof(suffix) - 1; ++i)
        if (name[length - (sizeof(suffix) - 1) + i] != suffix[i]) return 0;
    return 1;
}

static int persistent_node(const struct lk_fdt_event *event, void *context)
{
    struct persistent_discovery *state = context;
    if (event->type == LK_FDT_NODE_BEGIN) {
        if (event->depth == 1) state->reserved = equal(event->name, "reserved-memory");
        if (event->depth == 2) {
            state->target = state->reserved && persistent_name(event->name);
            if (state->target && state->found++) return -1;
        }
    } else if (event->type == LK_FDT_PROPERTY && event->depth == 2 && state->target) {
        if (equal(event->name, "compatible")) {
            if (state->compatible++ || !text(event, "mediatek,pstore")) return -1;
        } else if (equal(event->name, "reg")) {
            if (state->reg++ || event->size != 16) return -1;
            for (lk_u32 i = 0; i < 4; ++i) state->words[i] = lk_read_be32(event->value + i * 4);
        } else if (equal(event->name, "no-map")) {
            if (state->no_map++ || event->size) return -1;
        }
    }
    return 0;
}

static int bootargs_contains(const unsigned char *data, lk_u32 size, const char *needle)
{
    lk_u32 length = 0;
    while (needle[length]) ++length;
    if (!length || length > size) return 0;
    for (lk_u32 at = 0; at + length <= size; ++at) {
        lk_u32 i = 0;
        while (i < length && data[at + i] == (unsigned char)needle[i]) ++i;
        if (i == length) return 1;
    }
    return 0;
}

int lk_device_persistent_console(const struct lk_fdt *tree, struct lk_memory_range *range)
{
    if (!tree || !range) return -1;
    struct persistent_discovery state = {0};
    const unsigned char *args;
    lk_u32 size;
    if (!lk_fdt_visit(tree, persistent_node, &state) && state.found == 1 &&
        state.compatible && state.reg && state.no_map &&
        !state.words[0] && state.words[1] == 0x48090000 &&
        !state.words[2] && state.words[3] == 0xe0000 &&
        !lk_fdt_chosen_property(tree, "bootargs", &args, &size) && size &&
        bootargs_contains(args, size, "ramoops.mem_address=0x48090000") &&
        bootargs_contains(args, size, "ramoops.mem_size=0xe0000") &&
        bootargs_contains(args, size, "ramoops.console_size=0x40000") &&
        bootargs_contains(args, size, "ramoops.pmsg_size=0x10000")) {
        *range = (struct lk_memory_range){0x48120000, 0x40000};
        return 0;
    }
    /* Same /chosen rewrite hazard as the framebuffer: keep the window the live
     * FDT reserves (mblock-10-pstore, 0x48090000 + 0xe0000) and the stock
     * cmdline splits, so dmesg keeps 0x90000 and the console zone stays where
     * the running kernel looks for it. */
    *range = (struct lk_memory_range){0x48120000, 0x40000};
    return 0;
}
#endif
