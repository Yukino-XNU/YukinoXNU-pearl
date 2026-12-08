#include <lk/platform.h>
#include <lk/hardware.h>
#include <lk/smp.h>
#include <lk/xnu.h>
#include <lk/adt.h>
#include <lk/simplefb.h>
#include <lk/probe.h>
#include <platform/mt6895.h>
#ifdef LK_DIAGNOSTIC_WATCHDOG
#include <lk/log.h>
#include <platform/watchdog.h>
#endif

#ifndef LK_PEARL_MAIN_INDEX
#define LK_PEARL_MAIN_INDEX 0xffffffffU
#endif

/* Device-specific ADT fragments are optional so the platform can still build
 * for probes that do not link the board power adapter. */
__attribute__((weak)) int lk_device_xnu_touch(struct lk_adt_writer *w,
                                               const struct lk_xnu_environment *env)
{
    (void)w;
    (void)env;
    return 0;
}

__attribute__((weak)) int lk_device_xnu_power(struct lk_adt_writer *w,
                                               const struct lk_xnu_environment *env)
{
    (void)w;
    (void)env;
    return 0;
}

__attribute__((weak)) int lk_device_xnu_wifi(struct lk_adt_writer *w,
                                              const struct lk_xnu_environment *env)
{
    (void)w;
    (void)env;
    return 0;
}

__attribute__((weak)) int lk_device_xnu_gpu(struct lk_adt_writer *w,
                                          const struct lk_xnu_environment *env)
{
    (void)w;
    (void)env;
    return 0;
}

__attribute__((weak)) int lk_device_xnu_scp(struct lk_adt_writer *w,
                                          const struct lk_xnu_environment *env)
{
    (void)w;
    (void)env;
    return 0;
}

__attribute__((weak)) int lk_device_xnu_modem(struct lk_adt_writer *w,
                                            const struct lk_xnu_environment *env)
{
    (void)w;
    (void)env;
    return 0;
}

/* pearl's bootloader leaves apuart0 initialized (the live FDT names
 * serial@11001000 and the stock cmdline keeps 8250.nr_uarts=4). This is the
 * only log channel claimed before display handoff is verified. */
#define UART_THR 0x00U
#define UART_LSR 0x14U
#define UART_LSR_THRE (1U << 5)

static void putchar_uart(char ch)
{
    volatile lk_u32 *lsr = (volatile lk_u32 *)(lk_uptr)(LK_MT6895_UART0_BASE + UART_LSR);
    volatile lk_u32 *thr = (volatile lk_u32 *)(lk_uptr)(LK_MT6895_UART0_BASE + UART_THR);
    /* The stock cmdline disables kernel UART output, so do not let a dead
     * UART stall the loader for a million polls per character. */
    for (unsigned int retries = 0; retries < 1000; ++retries) {
        if (*lsr & UART_LSR_THRE) {
            *thr = (unsigned char)ch;
            return;
        }
    }
}

/* Bring-up policy: the stock bootloader leaves the AP watchdog running.
 * Stop it before the first log character so a slow UART or a long memory
 * plan cannot turn a software hang into a full reset. The base is the
 * watchdog@1c007000 address from pearl's live FDT; probe access keeps an
 * unexpected mapping from becoming a fatal data abort.
 */
static int watchdog_early;
static void stop_watchdog_early(void)
{
    if (watchdog_early) return;
    watchdog_early = 1;
    volatile lk_u32 *mode = (volatile lk_u32 *)(lk_uptr)0x1c007000;
    lk_u32 before = 0;
    if (lk_probe_read32(mode, &before) || before == ~(lk_u32)0 || !(before & 1U)) return;
    (void)lk_probe_write32(mode, (before & ~1U) | 0x22000000U);
}

/* Armed only across the XNU handoff: LK keeps the watchdog stopped while it
 * owns the device (a slow menu must not reset), but once the kernel runs
 * nobody pets it. A silent kernel death then produces a warm reset, which
 * preserves DRAM and therefore the kernel's stage radar. */
void lk_platform_watchdog_arm(void)
{
    volatile lk_u32 *mode = (volatile lk_u32 *)(lk_uptr)0x1c007000;
    lk_u32 value = 0;
    if (lk_probe_read32(mode, &value)) return;
    (void)lk_probe_write32(mode, (value & ~1U) | 0x22000001U);
}

void lk_platform_puts(const char *text)
{
    stop_watchdog_early();
    while (*text) {
        if (*text == '\n') putchar_uart('\r');
        putchar_uart(*text++);
    }
}

int lk_platform_reserved(const struct lk_fdt *tree, struct lk_memory_range *ranges,
                          lk_u32 capacity, lk_u32 *count)
{
    if (!ranges || !capacity || !count) return -1;
    *count = 0;
    lk_u64 base = 0, size = 0;
    int base_status = lk_fdt_chosen_u64(tree, "atag,videolfb-fb_base_l", &base);
    int size_status = lk_fdt_chosen_u64(tree, "atag,videolfb-vramSize", &size);
    if (base_status == -2 || size_status == -2) return 0;
    if (base_status || size_status || !size) return -1;
    ranges[0] = (struct lk_memory_range){base, size};
    *count = 1;
    return 0;
}

void lk_platform_hardware_layout(struct lk_hardware_layout *layout)
{
    /* MT6895 CPU/DSU and EMI backends are not verified yet. Report unknown
     * instead of reusing MT6985 register addresses or inventing RAM sizes. */
    *layout = (struct lk_hardware_layout){0};
}

int lk_platform_hardware_known(struct lk_hardware_info *info)
{
    if (!info) return -1;
    /* Values measured on this pearl, not read from the boot FDT:
     *   stock dmesg "smp: Brought up 1 node, 8 CPUs"          -> 8 PEs
     *   stock dmesg "Memory: ...K/12580860K available"        -> 12 GiB
     * MT6895 is 4x Cortex-A78 + 4x Cortex-A55, dual-channel.
     */
    if (info->cpu_status) {
        info->cores = 8;
        info->pes = 8;
        info->cpu_status = 0;
    }
    if (info->dram_status) {
        info->dram = (struct lk_dram_info){12ULL << 30, 1, 2, 1};
        info->dram_status = 0;
    }
    return 0;
}

int lk_platform_smp_config(lk_u32 hardware_pes, struct lk_smp_config *config)
{
    (void)hardware_pes;
    if (!config) return -1;
    /* pearl's live FDT: psci { compatible = "arm,psci-1.0"; method = "smc"; }.
     * MT6895 (Dimensity 8200) is 1+3+4, not 4+4:
     *   affinity 0x000..0x300  4x Cortex-A55  (capacity 0x17c)
     *   affinity 0x400..0x600  3x Cortex-A78  (performance-domains 0x00)
     *   affinity 0x700         1x Cortex-A78  (performance-domains 0x02,
     *                                          higher clock: the prime core)
     * The DTS labels all four big cores "cortex-a78" and gives them the same
     * capacity, so the prime core is only distinguishable by its power domain
     * and clock. LK runs at EL1, so PSCI reaches EL3 over SMC.
     */
    static const lk_u64 affinity[8] = {
        0x000, 0x100, 0x200, 0x300, 0x400, 0x500, 0x600, 0x700,
    };
    *config = (struct lk_smp_config){
        .conduit = LK_PSCI_SMC,
        .count = 8,
        /* Stable single-core baseline: hand off on A55 cpu0. */
        .main_parts = {0xd05 /* Cortex-A55 */, 0xd41 /* Cortex-A78 */},
        .main_index = LK_PEARL_MAIN_INDEX,
    };
    for (lk_u32 i = 0; i < config->count; ++i) config->affinity[i] = affinity[i];
    return 0;
}

#ifdef LK_DIAGNOSTIC_WATCHDOG
void lk_platform_watchdog_diagnostic(const struct lk_fdt *tree)
{
    struct lk_memory_range resource;
    if (mt6895_watchdog_resource(tree, &resource)) {
        lk_puts("YukinoXNU: AP watchdog resource refused\n");
        return;
    }
    lk_debug_event("watchdog.probe", resource.base);
    lk_u32 before = 0, after = 0;
    int status = mt6895_watchdog_stop((volatile void *)(lk_uptr)resource.base,
                                      resource.size, &before, &after);
    lk_debug_event("watchdog.before", before);
    lk_debug_event("watchdog.after", after);
    if (status) lk_puts("YukinoXNU: AP watchdog stop not confirmed\n");
    else lk_puts("YukinoXNU: AP watchdog stopped\n");
}
#endif

struct mt6895_serial_scan {
    int firmware;
    int android;
    const unsigned char *value;
    lk_u32 size;
};

static int mt6895_name_is(const char *name, const char *wanted)
{
    while (*name && *name == *wanted) {
        ++name;
        ++wanted;
    }
    return *name == *wanted;
}

static int mt6895_serial_visit(const struct lk_fdt_event *event, void *context)
{
    struct mt6895_serial_scan *scan = context;
    if (event->type == LK_FDT_NODE_BEGIN && event->depth == 1) {
        scan->firmware = mt6895_name_is(event->name, "firmware");
        scan->android = 0;
    } else if (event->type == LK_FDT_NODE_BEGIN && event->depth == 2) {
        scan->android = scan->firmware && mt6895_name_is(event->name, "android");
    } else if (event->type == LK_FDT_PROPERTY && event->depth == 2 &&
               scan->android && mt6895_name_is(event->name, "serialno")) {
        if (scan->value) return -1;
        scan->value = event->value;
        scan->size = event->size;
    }
    return 0;
}

static int mt6895_xnu_describe_serial(struct lk_adt_writer *w, const struct lk_fdt *tree)
{
    /* Stock Pearl LK passes this value in the live Android FDT. Keep it
     * available as board metadata independently of the iOS product profile. */
    struct mt6895_serial_scan scan = {0};
    if (!tree || lk_fdt_visit(tree, mt6895_serial_visit, &scan) ||
        scan.size < 2 || scan.size > 63 || scan.value[scan.size - 1]) return 0;
    for (lk_u32 i = 0; i < scan.size - 1; ++i) {
        unsigned char c = scan.value[i];
        if ((c < '0' || c > '9') && (c < 'A' || c > 'Z') &&
            (c < 'a' || c > 'z')) return 0;
    }
    return lk_adt_begin(w, "yukino-hardware") ||
        lk_adt_property(w, "bootloader-serial", scan.value, scan.size) ||
        lk_adt_end(w);
}

/* Publish the inherited framebuffer to the kernel's native console. Without
 * this node yukino_console_prepare() returns 0, the kernel skips its own text
 * console entirely and all kprintf/panic output stays invisible. */
static int mt6895_xnu_describe(struct lk_adt_writer *w, const struct lk_xnu_environment *env)
{
    if (!w || !env || !env->framebuffer) return -1;
    const struct lk_framebuffer *fb = env->framebuffer;
    if (lk_simplefb_validate(fb)) return -1;
    if (lk_adt_begin(w, "yukino-framebuffer") ||
        lk_adt_string(w, "compatible", "mediatek,mt6895-inherited-display") ||
        lk_adt_u64_pair(w, "reg", fb->base, fb->size) ||
        lk_adt_property(w, "width", &fb->width, 4) ||
        lk_adt_property(w, "height", &fb->height, 4) ||
        lk_adt_property(w, "stride", &fb->stride, 4) ||
        lk_adt_property(w, "format", &fb->format, 4) ||
        lk_adt_end(w)) return -1;
    lk_u32 read_only = env->root_partition ? 0 : 1;
    if (lk_adt_begin(w, "yukino-storage") ||
        lk_adt_string(w, "compatible", "mediatek,mt6895-ufshci") ||
        lk_adt_u64_pair(w, "reg", 0x112b0000ULL, 0x2300ULL) ||
        (env->root_partition && lk_adt_string(w, "root-partition", env->root_partition)) ||
        lk_adt_property(w, "read-only", &read_only, sizeof(read_only)) ||
        lk_adt_end(w)) return -1;
    return mt6895_xnu_describe_serial(w, env->tree) ||
        lk_device_xnu_touch(w, env) || lk_device_xnu_power(w, env) ||
        lk_device_xnu_wifi(w, env) || lk_device_xnu_gpu(w, env) ||
        lk_device_xnu_scp(w, env) || lk_device_xnu_modem(w, env);
}

static int mt6895_xnu_resources(const struct lk_fdt *tree, struct lk_xnu_io *io)
{
    (void)tree;
    if (!io) return -1;
    /* GICv3 from pearl's live FDT:
     *   gic reg = <0x0 0x0c000000 0x0 0x40000>, <0x0 0x0c040000 0x0 0x200000>
     * The soc window must contain both regions; publishing it also gives the
     * kernel an "arm-io" node, without which PE refuses to sample any clock
     * and the timebase stays zero.
     */
    *io = (struct lk_xnu_io){
        .soc = {0x0c000000ULL, 0x240000ULL},
        .gicd = {0x0c000000ULL, 0x40000ULL},
        .gicr = {0x0c040000ULL, 0x200000ULL},
        /* UFSHCI from pearl's live FDT (/soc/ufshci@112b0000). */
        .ufs = {0x112b0000ULL, 0x2300ULL},        /* UFS clock gate controllers (mtk_gate: sta 0x0, set 0x4, clr 0x8). */
        .ufs_ao_clk = {0x112b8000ULL, 0x1000ULL},
        .ufs_pdn_clk = {0x112bc000ULL, 0x1000ULL},

    };
    return 0;
}

static int mt6895_xnu_trace_io(const struct lk_fdt *tree, struct lk_memory_range *io)
{
    (void)tree;
    if (!io) return -1;
    /* The early-trace capsule needs one Device window it may fault on during
     * bootstrap; UART0 is the only MMIO the bring-up touches. */
    *io = (struct lk_memory_range){0x11001000, 0x1000};
    return 0;
}

void lk_platform_xnu_profile(struct lk_xnu_profile *profile)
{
    if (!profile) return;
    /* Bring-up profile: allow kernel entry so the LK to XNU handoff can be
     * exercised. LK verifies all eight PEs (4x A55 + 4x A78) and quiesces the
     * secondaries with PSCI CPU_OFF before handoff; the kernel starts them
     * again through YukinoCPU. Publishing every verified core is required:
     * with single_cpu set, prepare.c filters /cpus down to the boot CPU and
     * XNU can never discover the other seven. PSCI reaches EL3 over SMC and
     * the memory map is exported sparse (usable extents around the reserved
     * holes). ADT and boot_args use the generic describer because no
     * MT6895-specific devices are described yet.
     */
    *profile = (struct lk_xnu_profile){
        .model = "YukinoXNU MT6895 (pearl)",
        .compatible = "mediatek,mt6895",
        .unavailable = 0,
        .resources = mt6895_xnu_resources,
        .trace_io = mt6895_xnu_trace_io,
        .single_cpu = 0,
        .psci_method = LK_PSCI_SMC,
        /* Sparse export: the 31 reserved windows fragment the contiguous
         * span, and a contiguous window shrinks to 64 MiB, which cannot hold
         * the kernel VM. Keep the capsule enabled so the early stages stay
         * visible while the map is sparse. */
        .sparse_memory = 1,
    };
    /* Runtime assignment: a function pointer inside an aggregate initializer
     * becomes an absolute relocation, which the relocated boot image rejects. */
    profile->describe = mt6895_xnu_describe;
}

#ifdef LK_DIAGNOSTIC_RNG
#include <lk/secure_rng.h>
int lk_platform_secure_rng_config(const struct lk_fdt *tree, struct lk_secure_rng_config *cfg)
{
    (void)tree;
    if (cfg) *cfg = (struct lk_secure_rng_config){0};
    return -1; /* No verified secure-RNG protocol for pearl yet. */
}
#endif
