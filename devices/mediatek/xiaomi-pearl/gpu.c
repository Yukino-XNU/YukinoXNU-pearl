/* Pearl GPUEB handoff for the MT6895 mainline power client.
 * The live firmware carveout varies between bootloader layouts. Own an
 * isolated page inside LK's reserved Image instead of borrowing a fixed PA.
 * main.c excludes the entire Image before selecting the XNU RAM extents.
 */
#include <lk/adt.h>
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
        lk_adt_property(w, "owner-image", owner, sizeof(owner))) return -1;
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
