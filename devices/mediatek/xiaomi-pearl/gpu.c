/* Pearl GPUEB handoff. Keep the isolated LK page for normal power bring-up.
 * Also describe MEM_ID_GPUFREQ if the firmware node and the reserved-memory
 * entry agree, so the opt-in DVFS diagnostic can use the stock mailbox buffer. */
#include <lk/adt.h>
#include <lk/endian.h>
#include <lk/fdt.h>
#include <lk/memory.h>
#include <lk/xnu.h>
#if defined(LK_PEARL_CSF_BUNDLE)
#include <lk/pearl_csf.h>
extern char __gpu_csf_start[] __attribute__((visibility("hidden")));
extern char __gpu_csf_end[] __attribute__((visibility("hidden")));
extern char __gpu_csf_pool_start[] __attribute__((visibility("hidden")));
extern char __gpu_csf_pool_end[] __attribute__((visibility("hidden")));
#endif

extern char __image_start[] __attribute__((visibility("hidden")));
extern char __image_end[] __attribute__((visibility("hidden")));
static unsigned char shared[16384] __attribute__((aligned(16384)));

struct gpueb_memory {
    unsigned bus, node, fields;
    lk_u64 base, size, reserved_base, reserved_size;
};

static int gpueb_name(const char *name, const char *expected)
{
    while (*name && *name == *expected) { ++name; ++expected; }
    return *name == *expected;
}

static lk_u64 gpueb_cells(const unsigned char *value)
{
    return ((lk_u64)lk_read_be32(value) << 32) | lk_read_be32(value + 4);
}

static int gpueb_memory_event(const struct lk_fdt_event *event, void *context)
{
    struct gpueb_memory *mem = context;
    const unsigned char *v = event->value;
    const char *name = event->name;
    if (event->type == LK_FDT_NODE_BEGIN && event->depth == 1) {
        mem->bus = gpueb_name(name, "soc") ? 1 : gpueb_name(name, "reserved-memory") ? 2 : 0;
    } else if (event->type == LK_FDT_NODE_BEGIN && event->depth == 2) {
        mem->node = (mem->bus == 1 && gpueb_name(name, "gpueb@13c00000")) ? 1 :
            (mem->bus == 2 && gpueb_name(name, "mblock-38-me_GPUEB_SHARED")) ? 2 : 0;
    } else if (event->type == LK_FDT_PROPERTY && event->depth == 2) {
        unsigned field = 0;
        static const char freq_name[] = "MEM_ID_GPUFREQ";
        if (mem->node == 1 && gpueb_name(name, "gpueb_mem_addr") && event->size == 8) {
            mem->base = gpueb_cells(v);
            field = 1;
        } else if (mem->node == 1 && gpueb_name(name, "gpueb_mem_size") && event->size == 8) {
            mem->size = gpueb_cells(v);
            field = 2;
        } else if (mem->node == 1 && gpueb_name(name, "gpueb_mem_table") && event->size >= 8 &&
            lk_read_be32(v) == 0 && lk_read_be32(v + 4) == 0x1000) {
            field = 4;
        } else if (mem->node == 1 && gpueb_name(name, "gpueb_mem_name_table") &&
            event->size >= sizeof(freq_name) && gpueb_name((const char *)v, freq_name)) {
            field = 8;
        } else if (mem->node == 2 && gpueb_name(name, "reg") && event->size == 16) {
            mem->reserved_base = gpueb_cells(v);
            mem->reserved_size = gpueb_cells(v + 8);
            field = 16;
        } else if (mem->node == 2 && gpueb_name(name, "no-map") && !event->size) {
            field = 32;
        }
        if (mem->fields & field) return -1;
        mem->fields |= field;
    }
    return 0;
}

static int describe_shipping_gpufreq(struct lk_adt_writer *w, const struct lk_xnu_environment *env)
{
    struct gpueb_memory mem = {0};
    if (!env->memory_map || lk_fdt_visit(env->tree, gpueb_memory_event, &mem) ||
        mem.fields != 63 || mem.base != mem.reserved_base || mem.size != mem.reserved_size ||
        mem.size != 0x200000 || (mem.base & (LK_XNU_PAGE_SIZE - 1)) ||
        mem.base < 0x40000000ULL || mem.base > 0x100000000ULL - mem.size) return 0;

    const struct lk_memory_range stock = {mem.base, mem.size};
    for (unsigned i = 0; i < env->memory_map->reserved_count; ++i) {
        if (lk_memory_range_contains(&env->memory_map->reserved[i], &stock)) {
            const lk_u64 range[] = {mem.base, mem.size};
            return lk_adt_property(w, "stock-gpufreq", range, sizeof(range));
        }
    }
    return 0;
}

int lk_device_xnu_gpu(struct lk_adt_writer *, const struct lk_xnu_environment *);

int lk_device_xnu_gpu(struct lk_adt_writer *w, const struct lk_xnu_environment *env)
{
    struct lk_memory_range ranges[6];
    struct lk_fdt_resource_request req = {
        .compatible = "mediatek,gpueb", .first_address = 0x13c40000,
        .ranges = ranges, .capacity = 6,
    };
    static const lk_u64 expected[6][2] = {
        {0x13c40000, 0x22000}, {0x13c5fd80, 0x280},
        {0x13c62004, 4}, {0x13c62074, 4},
        {0x13c62000, 4}, {0x13c62078, 4},
    };
    if (!w || !env || !env->tree ||
        lk_fdt_identity_bus_resources(env->tree, "soc", &req) || req.count != 6)
        return 0;
    for (unsigned i = 0; i < 6; ++i)
        if (ranges[i].base != expected[i][0] || ranges[i].size != expected[i][1])
            return 0;
    const lk_u64 owner[] = {(lk_uptr)__image_start,
        (lk_uptr)__image_end - (lk_uptr)__image_start};
    /* Version, reserved page, page bytes, MEM_ID_GPUFREQ bytes, TX/RX offsets.
     * The TX/RX positions follow Pearl's live send_table/recv_table: 4/47
     * four-byte slots, eight words per message. MT6993 uses another layout.
     */
    const lk_u64 contract[] = {1, (lk_uptr)shared, sizeof(shared), 0x1000, 16, 188};
    memset(shared, 0, sizeof(shared));
    if (lk_adt_begin(w, "yukino-gpu") ||
        lk_adt_string(w, "compatible", "xiaomi,pearl-gpueb") ||
        lk_adt_property(w, "handoff", contract, sizeof(contract)) ||
        lk_adt_property(w, "owner-image", owner, sizeof(owner)) ||
        describe_shipping_gpufreq(w, env)) return -1;
#if defined(LK_PEARL_CSF_BUNDLE)
    const lk_u64 csf[] = {1, (lk_uptr)__gpu_csf_start,
        (lk_uptr)__gpu_csf_end - (lk_uptr)__gpu_csf_start,
        (lk_uptr)__gpu_csf_pool_start,
        (lk_uptr)__gpu_csf_pool_end - (lk_uptr)__gpu_csf_pool_start,
        0x59f1a1219975509dULL};
    if (csf[2] != PEARL_CSF_FW_BYTES || csf[4] != PEARL_CSF_POOL_BYTES ||
        ((csf[1] | csf[3]) & 16383)) return -1;
    memset(__gpu_csf_pool_start, 0, PEARL_CSF_POOL_BYTES);
    if (lk_adt_property(w, "csf-handoff", csf, sizeof(csf))) return -1;
#endif
    return lk_adt_end(w);
}
