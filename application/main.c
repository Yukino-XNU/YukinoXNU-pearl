#include <lk/boot.h>
#include <lk/fdt.h>
#include <lk/platform.h>
#include <lk/device.h>
#include <lk/log.h>
#include <lk/pstore.h>
#include <lk/cpu.h>
#include <lk/font.h>
#include <lk/hardware.h>
#include <lk/smp.h>
#include <lk/memu.h>
#include <lk/pearl_android.h>
#include <lk/pearl_options.h>
#include <lk/pearl_power.h>
#include <lk/xnu.h>
#include <lk/xnu_payload.h>
#include <lk/xnu_trace.h>
#include <lk/probe.h>
#ifdef LK_DIAGNOSTIC_IRQ
#include <lk/gic.h>
#endif
#include <lk/entropy.h>
/* Diagnostic-only: render the boot menu through the text console so the
 * complete LK transcript (including tree/handoff failures) stays visible. */
#ifndef LK_TEXT_MENU
#define LK_TEXT_MENU 0
#endif
/* Build identity string: changes per experiment so the boot screen proves
 * which image is actually running. */
#ifndef YUKINO_EXPERIMENT
#define YUKINO_EXPERIMENT "pearl"
#endif
#if defined(LK_DIAGNOSTIC_RNG) || defined(LK_PLATFORM_SECURE_RNG)
#include <lk/secure_rng.h>
#endif

extern char __image_start[] __attribute__((visibility("hidden")));
extern char __image_end[] __attribute__((visibility("hidden")));
extern char __core_end[] __attribute__((visibility("hidden")));

volatile struct lk_boot_status lk_boot_status;

#ifdef LK_DIAGNOSTIC_RAMOOPS
static char previous_pstore_tail[4096];
static unsigned previous_pstore_bytes,previous_pstore_captured;
const char *lk_previous_pstore_tail(unsigned *bytes)
{
    if(bytes)*bytes=previous_pstore_bytes;
    return previous_pstore_tail;
}
/* Read the previous boot's ramoops console tail before LK reinitialises it. */
static void report_last_pstore(void)
{
    if(!previous_pstore_captured){
        previous_pstore_captured=1;
        volatile const unsigned char *base = (volatile const unsigned char *)0x48120000ULL;
        volatile const lk_u32 *header = (volatile const lk_u32 *)base;
        lk_u32 size = header[2];
        if (header[0] != 0x43474244U || !size || size > 0x40000U - 12U) return;
        lk_u32 begin = size > sizeof(previous_pstore_tail) ? size - sizeof(previous_pstore_tail) : 0;
        previous_pstore_bytes=size-begin;
        for(unsigned i=0;i<previous_pstore_bytes;++i)previous_pstore_tail[i]=(char)base[12+begin+i];
    }
    if(!previous_pstore_bytes)return;
    lk_puts("YukinoXNU: last pstore tail:\n");
    char line[129]; lk_u32 n = 0;
    for (lk_u32 i = 0; i < previous_pstore_bytes; ++i) {
        char c = previous_pstore_tail[i];
        line[n++] = c;
        if (c == '\n' || n == sizeof(line) - 1) {
            line[n] = 0;
            lk_puts(line);
            n = 0;
        }
    }
    if (n) { line[n] = 0; lk_puts(line); }
}
#else
static void report_last_pstore(void) {}
const char *lk_previous_pstore_tail(unsigned *bytes)
{
    if(bytes)*bytes=0;
    return 0;
}
#endif

#ifdef LK_DIAGNOSTIC_PROBE
/* Stage breadcrumbs for the ramoops console zone. The last value published
 * before a hang survives the watchdog reset and shows up in pstore, which is
 * the only output channel proven to work on pearl so far.
 */
/* Bring-up display policy. LK_XNU_TRACE_DRAW=0 hands the framebuffer to the
 * kernel's own text console (-v), which is the only way to read its kprintf
 * and panic output. LK_XNU_WATCHDOG_AUTORESET=1 re-arms the AP watchdog at
 * handoff so a silent kernel death becomes a warm reset (radar replays). */
#define LK_XNU_WATCHDOG_AUTORESET    0

static void probe_mark(lk_u32 stage)
{
    volatile unsigned char *slot = (volatile unsigned char *)(0x48120000ULL + 20);
    slot[0] = (unsigned char)('0' + (stage / 100) % 10);
    slot[1] = (unsigned char)('0' + (stage / 10) % 10);
    slot[2] = (unsigned char)('0' + stage % 10);
    slot[3] = ' ';
    __asm__ volatile("dsb sy" ::: "memory");
}

/* Append text to the ramoops console zone without going through the log
 * layer: the length word is written last, so a reset mid-update still leaves
 * the previous length readable by the kernel (size == 0 means "no data").
 */
static void probe_log(const char *text)
{
    static lk_u32 offset;
    volatile unsigned char *base = (volatile unsigned char *)0x48120000ULL;
    while (*text && offset < 0x40000U - 12U) base[12 + offset++] = (unsigned char)*text++;
    ((volatile lk_u32 *)base)[1] = 0;
    __asm__ volatile("dsb sy" ::: "memory");
    ((volatile lk_u32 *)base)[2] = offset;
    __asm__ volatile("dsb sy" ::: "memory");
}

static void probe_hex(lk_u32 value)
{
    static const char digits[] = "0123456789abcdef";
    char text[9];
    text[8] = 0;
    for (lk_u32 i = 0; i < 8; ++i) text[7 - i] = digits[(value >> (4 * i)) & 15];
    probe_log(text);
}
#else
#define probe_mark(stage) ((void)0)
#define probe_log(text) ((void)0)
#define probe_hex(value) ((void)0)
#endif

static struct lk_memory_map memory_map;
static struct lk_fdt boot_tree;
static struct lk_fb_console framebuffer_console;
static struct lk_fb_glyph_cache glyph_cache __attribute__((section(".scratch"), aligned(8)));
static lk_u32 counter_frequency;
static lk_u64 boot_ticks, first_frame_us;
static struct lk_hardware_info hardware;
static struct lk_smp_result smp_result;
static struct lk_xnu_boot xnu_boot;
static struct lk_memu boot_menu;
static struct lk_memu_entry boot_entries[3];
static struct lk_memu_entry advanced_entries[5];
#if defined(LK_XNU_BOOTSTRAP) && defined(LK_DEBUG)
static void trace_hex(char *p, lk_u64 v)
{
    for (unsigned i = 0; i < 16; ++i) p[i] = "0123456789abcdef"[(v >> ((15-i)*4)) & 15];
}
/* Retained LK capsule: no FDT, allocation, serial or persistent-memory access.
 * Kernel bootstrap maps only this capsule, its pixels and display registers. */
/* Stages are shown in a fixed 12-entry window that is repainted in place.
 * Appending every stage scrolled the console and left ghosted, overlapping
 * lines (the kernel remaps the framebuffer write-combine while LK keeps
 * drawing), which made the screen unreadable exactly when it mattered. */
/* The kernel reports stages through a callback while it boots. Print each one
 * as an ordinary console line so the output scrolls like a terminal instead of
 * repainting a fixed block (which flickered and lost earlier stages). */
static lk_u32 xnu_trace_count;

static void xnu_trace_line(unsigned char stage)
{
    static const char digits[] = "0123456789abcdef";
    char line[] = "XNU early stage=00\n";
    line[sizeof("XNU early stage=")-1] = digits[(stage >> 4) & 15];
    line[sizeof("XNU early stage=")] = digits[stage & 15];
    lk_simplefb_puts(line, &framebuffer_console);
    xnu_trace_count++;
}

/* Pixel-level progress: text rendering depends on console state that the
 * kernel can disturb, so also drop one white dot per stage along the bottom
 * row. If the dots keep appearing while the text stalls, the console is the
 * problem; if the dots stop too, the CPU really stopped. */
__attribute__((unused)) static void xnu_trace_pixel(lk_u32 index)
{
    const struct lk_framebuffer *fb = &framebuffer_console.framebuffer;
    if (!fb->base || !fb->stride || !fb->width || !fb->height || index >= 200) return;
    lk_u32 x = index * 4;
    if (x >= fb->width) return;
    /* Draw into the console's own surface (console->pixels), which is what the
     * glyph renderer and flush actually use; framebuffer.base may be only the
     * panel window behind a shadow surface. */
    volatile lk_u32 *row = (volatile lk_u32 *)(lk_uptr)
        (framebuffer_console.pixels + (lk_u64)6 * fb->stride);
    row[x / 4] = 0xffffffffU;
    __asm__ volatile("dsb sy" ::: "memory");
    /* simplefb renders into its own surface and pushes dirty rows; a raw poke
     * only reaches the panel once it is flushed. */
    lk_simplefb_flush(&framebuffer_console);
}


static void xnu_early_trace(lk_u64 stage, lk_u64 esr, lk_u64 elr, lk_u64 far)
{
    /* LK owns the panel for the whole boot; the kernel vc's geometry does not
     * match this panel yet, so every kprintf character is drawn here. */
    /* Characters from the kernel's own console are forwarded verbatim so panic
     * text appears inline; stages become one scrolling line each. */
    if (stage >= 0x100 && stage <= 0x1ff) {
        char text[] = {(char)stage, 0};
        lk_simplefb_puts(text, &framebuffer_console);
        return;
    }
    xnu_trace_line((unsigned char)stage);
    if (stage == 0xff || (stage >= 0xfb && stage <= 0xfd)) {
        char fault[] = "ESR=0000000000000000 ELR=0000000000000000 FAR=0000000000000000\n";
        trace_hex(fault+4, esr); trace_hex(fault+25, elr); trace_hex(fault+46, far);
        lk_simplefb_puts(fault, &framebuffer_console);
    }
}
#endif
static _Noreturn void main_continue(void);

static lk_u64 trace_phase(const char *name, lk_u64 start)
{
#ifdef LK_DEBUG
    lk_u64 now = lk_cpu_ticks();
    if (name) lk_debug_event(name, lk_cpu_ticks_to_us(now - start, counter_frequency));
    return now;
#else
    (void)name; (void)start;
    return 0;
#endif
}

#ifdef LK_DIAGNOSTIC_RAMOOPS
static int in_ram(struct lk_memory_range range)
{
    for (lk_u32 i = 0; i < memory_map.bank_count; ++i)
        if (lk_memory_range_contains(&memory_map.banks[i], &range)) return 1;
    return 0;
}
#endif

static int overlaps_boot_data(struct lk_memory_range range,
                              const struct lk_memory_range *extra, lk_u32 count)
{
    if (!range.size || range.size > ~(lk_u64)0 - range.base) return 1;
    for (lk_u32 i = 0; i < count; ++i)
        if (extra[i].size > ~(lk_u64)0 - extra[i].base ||
            (range.base < extra[i].base + extra[i].size &&
             extra[i].base < range.base + range.size)) return 1;
    return 0;
}
#ifdef LK_DIAGNOSTIC_DISPLAY
static int native_present_needed;
static lk_u32 console_frames;

static void present_console(void *context)
{
    (void)context;
    if (!console_frames) lk_debug_event("display.first_frame.begin", lk_boot_status.stage);
    int status = lk_device_framebuffer_present();
    if (!status) {
        if (!console_frames) {
            first_frame_us = lk_cpu_ticks_to_us(lk_cpu_ticks() - boot_ticks, counter_frequency);
            lk_debug_event("display.first_frame.done", lk_boot_status.stage);
        }
        ++console_frames;
        return;
    }
    /* No sink recursion or repeated long waits if the panel stops responding.
     * RAM/pstore logging continues without further command-panel submissions.
     */
    lk_simplefb_set_present(&framebuffer_console, 0, 0);
    lk_boot_status.framebuffer_status = 4;
    lk_debug_event("display.present.status", (lk_u64)status);
    lk_log_write("YukinoXNU: live console refresh stopped; frame unconfirmed\n");
}
#endif

static _Noreturn void lk_halt(void)
{
    __asm__ volatile("dsb sy" ::: "memory");
    for (;;) {
        __asm__ volatile("wfe");
    }
}

/* Local wrapper keeps the function pointer in the same translation unit and
 * avoids a GOT entry in the PIE bootloader. */
#if !LK_TEXT_MENU
static void render_miuix(const struct lk_memu *menu, void *context)
{
    lk_memu_render_miuix(menu, context);
}
#endif

/* First-frame hook: keep the boot transcript off the panel, then attach the
 * text sink for post-menu output (handoff failures and kernel-adjacent logs). */
static void attach_live_console(void *context)
{
    if (lk_log_attach_live(lk_simplefb_puts, context))
        lk_debug_event("console.live_attach.status", 1);
}

static void open_advanced(void *context)
{
    struct lk_memu *menu = context;
    menu->page = 1;
    menu->entries = advanced_entries;
    menu->count = 5;
    menu->selected = 0;
}

static void close_advanced(void *context)
{
    struct lk_memu *menu = context;
    menu->page = 0;
    menu->entries = boot_entries;
    menu->count = 3;
    menu->selected = 1;
}

static void toggle_debug_mode(void *context)
{
    (void)context;
    lk_usb_mode = lk_usb_mode == LK_PEARL_USB_DEBUG ? LK_PEARL_USB_APPLE : LK_PEARL_USB_DEBUG;
}

static void boot_ios(void *context)
{
    if (lk_xnu_patch_options(&xnu_boot, lk_usb_mode)) {
        lk_puts("YukinoXNU: cannot apply Debug Mode boot arguments\n");
        return;
    }
    lk_xnu_enter(context);
}

/* Menu idle: publish a coalesced console scroll once its window expires. */
static void menu_idle(void *context)
{
    lk_simplefb_flush(context);
}

static void inspect_fdt(lk_u64 address)
{
    probe_mark(8);
    lk_u64 phase_ticks = trace_phase(0, 0);
    lk_debug_event("fdt.address", address);
    lk_boot_status.fdt_status = 1;
    lk_boot_status.memory_status = 1;
    lk_boot_status.framebuffer_status = 0;
    if (!address || (address & 7) ||
        lk_fdt_open((const void *)(lk_uptr)address, LK_FDT_MAX_SIZE, &boot_tree)) {
        lk_puts("YukinoXNU: invalid bootloader FDT\n");
        return;
    }
    probe_mark(9);
    lk_boot_status.fdt_status = 0;
    lk_boot_status.fdt_size = boot_tree.total_size;
    lk_puts("YukinoXNU: bootloader FDT validated\n");
    struct lk_memory_range extra[8] = {
        {lk_boot_status.image_base, lk_boot_status.image_size},
        {address, boot_tree.total_size},
    };
    lk_u32 extra_count = 2, platform_count = 0;
    lk_u64 start = 0, end = 0;
    int start_status = lk_fdt_chosen_u64(&boot_tree, "linux,initrd-start", &start);
    int end_status = lk_fdt_chosen_u64(&boot_tree, "linux,initrd-end", &end);
    if (start_status != -2 || end_status != -2) {
        if (start_status || end_status || start >= end) {
            lk_puts("YukinoXNU: invalid initrd bounds; memory plan refused\n");
            return;
        }
        lk_boot_status.initrd_start = start;
        lk_boot_status.initrd_end = end;
        extra[extra_count++] = (struct lk_memory_range){start, end - start};
        lk_puts("YukinoXNU: initrd located (not loaded)\n");
    }
    struct lk_framebuffer framebuffer;
    int framebuffer_status = lk_device_framebuffer(&boot_tree, &framebuffer);
    lk_debug_event("framebuffer.metadata.status", (lk_u64)framebuffer_status);
    if (!framebuffer_status && lk_simplefb_validate(&framebuffer)) framebuffer_status = -1;
    if (!framebuffer_status) {
        if (overlaps_boot_data((struct lk_memory_range){framebuffer.base, framebuffer.size},
                                extra, extra_count)) framebuffer_status = -1;
        if (!framebuffer_status) {
            extra[extra_count++] = (struct lk_memory_range){framebuffer.base, framebuffer.size};
        }
    }
    if (!framebuffer_status) {
        lk_u32 scale = LK_FONT_DEFAULT_SCALE;
        /* Bind before the memory plan: an unresolvable FDT must still leave a
         * visible console, otherwise every later failure is silent. */
        if (lk_simplefb_bind(&framebuffer_console, &framebuffer,
                (void *)(lk_uptr)framebuffer.base, framebuffer.size, scale)) {
            framebuffer_status = -1;
        } else {
            (void)lk_simplefb_set_glyph_cache(&framebuffer_console, &glyph_cache);
#ifdef LK_DIAGNOSTIC_DISPLAY
            if (native_present_needed)
                lk_simplefb_set_present(&framebuffer_console, present_console, 0);
#endif
            if (counter_frequency) lk_simplefb_set_clock(&framebuffer_console, lk_cpu_ticks);
            /* Refresh partial scroll batches at 60Hz so the log advances like
             * a virtual console instead of jumping once every 100ms. A full
             * 16-line batch still publishes immediately. */
            lk_simplefb_set_scroll_batch(&framebuffer_console,
                                         counter_frequency >= 60 ? counter_frequency / 60 : 0);
            /* The console is the dominant MMIO writer. Map it normal
             * non-cacheable so stores can combine; the D-cache stays off so
             * the XNU handoff needs no cache maintenance. */
            if (lk_cpu_mmu_enable(lk_boot_status.exception_level,
                                  framebuffer.base, framebuffer.size))
                lk_debug_event("console.mmu.unavailable", 0);
            else
                lk_debug_event("console.mmu.identity", framebuffer.base);
            lk_debug_event("framebuffer.first_row.begin", framebuffer.base);
            lk_simplefb_begin(&framebuffer_console);
            /* Keep the panel silent until the graphical menu owns it.  The
             * retained log still goes to RAM/pstore/UART for diagnostics. */
            framebuffer_status = 0;
            lk_memu_splash_miuix(&framebuffer_console);
#if LK_TEXT_MENU
            /* Text diagnostic mode: show the complete LK transcript, including
             * XNU device-tree preparation failures that happen before the
             * menu is opened. */
            attach_live_console(&framebuffer_console);
#endif
            lk_debug_event("framebuffer.background.complete", !framebuffer_console.clear_from);
        }
    }
    if (lk_boot_status.framebuffer_status != 4)
        lk_boot_status.framebuffer_status = !framebuffer_status ? 1 : framebuffer_status == -2 ? 2 : 3;
    (void)trace_phase("boot.replay_us", phase_ticks);
    if (!framebuffer_status) {
        lk_puts("YukinoXNU: simplefb ready; screen text muted until menu\n");
    }
    else if (framebuffer_status == -2) lk_puts("YukinoXNU: no simple-framebuffer description; screen log unavailable\n");
    else lk_puts("YukinoXNU: framebuffer description refused\n");

    int platform_status = lk_platform_reserved(&boot_tree, extra + extra_count,
                                               8 - extra_count, &platform_count);
    probe_log("20p="); probe_hex((lk_u32)platform_status);
    probe_log(" pc="); probe_hex(platform_count);
    probe_log(" ec="); probe_hex(extra_count);
    probe_log("\n");
    int memory_status = -1;
    if (!platform_status && platform_count <= 8 - extra_count)
        memory_status = lk_device_memory_discover(&boot_tree, extra,
                                                   extra_count + platform_count, &memory_map);
    probe_log("21m="); probe_hex((lk_u32)memory_status);
    probe_log(" b="); probe_hex(memory_map.bank_count);
    probe_log(" r="); probe_hex(memory_map.reserved_count);
    probe_log(" u="); probe_hex(memory_map.usable_count);
    probe_log("\n");
    lk_puts("YukinoXNU: platform_reserved rc="); lk_puthex((lk_u64)platform_status);
    lk_puts(" pc="); lk_putdec(platform_count); lk_puts("\n");
    lk_puts("YukinoXNU: memory_discover rc="); lk_puthex((lk_u64)memory_status);
    lk_puts(" banks="); lk_putdec(memory_map.bank_count);
    lk_puts(" reserved="); lk_putdec(memory_map.reserved_count);
    lk_puts(" usable="); lk_putdec(memory_map.usable_count); lk_puts("\n");
    if (platform_status || platform_count > 8 - extra_count || memory_status) {
        lk_puts("YukinoXNU: unsupported or invalid memory description\n");
        return;
    }
    lk_boot_status.memory_status = 0;
    lk_debug_event("memory.planned", memory_map.total_ram);
    probe_mark(10);
    phase_ticks = trace_phase("boot.metadata_us", phase_ticks);
#ifdef LK_DIAGNOSTIC_RAMOOPS
    struct lk_memory_range persistent;
    int persistent_status = lk_device_persistent_console(&boot_tree, &persistent);
    probe_mark(13);
    probe_log("13 rc="); probe_hex((lk_u32)persistent_status);
    probe_log(" b="); probe_hex((lk_u32)persistent.base);
    probe_log(" n="); probe_hex((lk_u32)persistent.size);
    probe_log("\n");
    const char *persistent_stage = "profile";
    if (!persistent_status) {
        if (!in_ram(persistent)) { persistent_status = -1; persistent_stage = "RAM bounds"; }
        probe_mark(14);
        probe_log("14 rc="); probe_hex((lk_u32)persistent_status);
        probe_log(" inram="); probe_hex((lk_u32)in_ram(persistent));
        probe_log("\n");
        if (overlaps_boot_data(persistent, extra, extra_count)) {
            persistent_status = -1; persistent_stage = "overlap";
        }
        probe_mark(15);
        probe_log("15 rc="); probe_hex((lk_u32)persistent_status);
        probe_log(" ovl="); probe_hex((lk_u32)overlaps_boot_data(persistent, extra, extra_count));
        probe_log(" cnt="); probe_hex(extra_count);
        probe_log("\n");
        if (!persistent_status) {
            persistent_stage = "bind";
            persistent_status = lk_log_persist_attach(
                (volatile void *)(lk_uptr)persistent.base, (lk_u32)persistent.size);
            probe_mark(16);
            probe_log(" rc="); probe_hex((lk_u32)persistent_status);
            probe_log(" len="); probe_hex(lk_log_record.length);
            probe_log(" drop="); probe_hex((lk_u32)lk_log_record.dropped);
            probe_log(" addr="); probe_hex((lk_u32)(persistent.base >> 32));
            probe_log("\n");
            if (persistent_status) {
                volatile void *mapping = (volatile void *)(lk_uptr)persistent.base;
                struct lk_pstore_header header;
                if (!lk_pstore_console_read_header(mapping, (lk_u32)persistent.size, &header)) {
                    lk_puts("YukinoXNU: ramoops header sig="); lk_puthex(header.signature);
                    lk_puts(" start="); lk_puthex(header.start);
                    lk_puts(" size="); lk_puthex(header.size); lk_puts("\n");
                    if (!lk_pstore_console_prepare_empty(mapping, (lk_u32)persistent.size)) {
                        persistent_status = lk_log_persist_attach(mapping, (lk_u32)persistent.size);
                        if (!persistent_status) lk_puts("YukinoXNU: initialized empty corot ramoops header\n");
                    }
                }
            }
        }
    }
    if (persistent_status) {
        lk_puts("YukinoXNU: persistent console refused at "); lk_puts(persistent_stage);
        lk_puts(" status="); lk_puthex((lk_u64)persistent_status); lk_puts("\n");
    } else lk_puts("YukinoXNU: " LK_DEVICE_CODENAME " ramoops diagnostic v1 attached\n");
    lk_debug_event("pstore.status", (lk_u64)persistent_status);
    probe_mark(11);
#endif
#ifdef LK_DIAGNOSTIC_WATCHDOG
    lk_platform_watchdog_diagnostic(&boot_tree);
#endif
#ifdef LK_DIAGNOSTIC_DISPLAY
    if (framebuffer_status == -2) {
        lk_debug_event("display.handoff.begin", 0);
        framebuffer_status = lk_device_framebuffer_handoff(&boot_tree, &framebuffer);
        lk_debug_event("display.handoff.status", (lk_u64)framebuffer_status);
        if (!framebuffer_status && lk_simplefb_validate(&framebuffer)) framebuffer_status = -1;
        if (!framebuffer_status) {
            if (overlaps_boot_data((struct lk_memory_range){framebuffer.base, framebuffer.size},
                                    extra, extra_count)) framebuffer_status = -1;
            if (!framebuffer_status) {
                /* Native scanout is discovered after the initial memory plan.
                 * Exclude its entire canvas before any XNU allocation. */
                if (lk_memory_add_range(memory_map.reserved, &memory_map.reserved_count,
                        LK_MEMORY_MAX_RESERVED, framebuffer.base, framebuffer.size) ||
                    lk_memory_finalize(&memory_map)) {
                    lk_boot_status.memory_status = 1;
                    lk_puts("YukinoXNU: framebuffer reservation failed; XNU loading disabled\n");
                }
                native_present_needed = 1;
            }
        }
    }
#endif
    phase_ticks = trace_phase("boot.platform_us", phase_ticks);
    lk_boot_status.ram_bytes = memory_map.total_ram;
    lk_boot_status.usable_bytes = memory_map.total_usable;
    lk_boot_status.reserved_ranges = memory_map.reserved_count;
    lk_boot_status.dynamic_requests = memory_map.dynamic_count;
}

static void report_hardware(void)
{
    const struct lk_hardware_info info = hardware;
    if (!info.cpu_status) {
        lk_puts("YukinoXNU: CPU cores (DSU)="); lk_putdec(info.cores);
        lk_puts(" PEs="); lk_putdec(info.pes);
        lk_puts("\n");
    } else lk_puts("YukinoXNU: CPU cores (hardware)=unknown\n");
    if (!info.dram_status) {
        lk_puts("YukinoXNU: physical RAM (EMI)="); lk_putdec(info.dram.bytes / (1024 * 1024));
        lk_puts(" MiB controllers="); lk_putdec(info.dram.controllers);
        lk_puts(" channels="); lk_putdec(info.dram.channels);
        lk_puts(" max_ranks="); lk_putdec(info.dram.ranks); lk_puts("\n");
    } else lk_puts("YukinoXNU: physical RAM (hardware)=unknown\n");
    lk_debug_event("hardware.cpu.status", (lk_u64)info.cpu_status);
    lk_debug_event("hardware.dram.status", (lk_u64)info.dram_status);
}

_Noreturn void lk_main(lk_u64 x0, lk_u64 x1, lk_u64 x2, lk_u64 x3,
                      lk_u64 exception_level, lk_u64 sctlr)
{
    probe_mark(1);
    lk_log_init();
    probe_mark(2);
    lk_puts("YukinoXNU Booted\n");
    /* Build identity: this string changes with every experiment, so the
     * screen proves which image is really running. */
    lk_puts("YukinoXNU: experiment=" YUKINO_EXPERIMENT "\n");
    /* Replay the kernel's RAM radar from the previous run: it records stages
     * without depending on the trace capsule, which the kernel clobbers once
     * it starts writing near boot_args. Survives a forced reset. The two
     * regions are fixed Pearl addresses and may be unmapped on other boards. */
#if DEVICE_XIAOMI_PEARL
    {
        /* Read-only dump of the ramoops console zone: proves whether the
         * kernel's record reached DRAM and survived the warm reset. */
        volatile const unsigned char *z = (volatile const unsigned char *)(lk_uptr)0x48120000ULL;
        lk_u32 sig = *(volatile const lk_u32 *)(z + 0);
        lk_u32 start = *(volatile const lk_u32 *)(z + 4);
        lk_u64 size = *(volatile const lk_u64 *)(z + 8);
        lk_puts("YukinoXNU: pstore sig="); lk_puthex(sig);
        lk_puts(" start="); lk_putdec(start);
        lk_puts(" size="); lk_putdec(size);
        lk_puts(" data=");
        lk_puts("\n");
        lk_puts("YukinoXNU: pstore count=");
        lk_putdec(*(volatile const lk_u32 *)(z + 0x200));
        lk_puts(" last="); lk_puthex(*(volatile const lk_u32 *)(z + 0x204));
        lk_puts("\n");
        lk_puts("YukinoXNU: pstore stages=");
        for (lk_u32 i = 0; i < 400 && i < size; ++i) {
            unsigned char c = z[16 + i];
            char one[2] = {(char)(c >= 32 && c < 127 ? c : '.'), 0};
            lk_puts(one);
        }
        lk_puts("\n");
    }
    {
        static const char digits[] = "0123456789abcdef";
        volatile const lk_u32 *ring = (volatile const lk_u32 *)(lk_uptr)0x48090000ULL;
        if (ring[0] == 0x52414452U && ring[1] && ring[1] <= 64) {
            lk_puts("YukinoXNU: last XNU stages=");
            lk_putdec(ring[1]); lk_puts("\n");
            char line[] = "  stage=00\n";
            for (lk_u32 i = 0; i < ring[1]; ++i) {
                lk_u32 s = ring[2 + i] & 0xff;
                line[8] = digits[(s >> 4) & 15];
                line[9] = digits[s & 15];
                lk_puts(line);
            }
        }
    }
#endif
    probe_mark(3);
    lk_cpu_enable_icache(exception_level);
    counter_frequency = lk_cpu_counter_frequency();
    boot_ticks = lk_cpu_ticks();
    lk_puts("YukinoXNU: platform=" LK_SOC_VENDOR " name=" LK_SOC_NAME "\n");
    probe_mark(4);
    lk_debug_event("entry.el", exception_level);
    lk_boot_status.magic = 0x4c4b424f4f543031ULL;
    lk_boot_status.stage = LK_STAGE_ENTERED;
    lk_boot_status.args[0] = x0;
    lk_boot_status.args[1] = x1;
    lk_boot_status.args[2] = x2;
    lk_boot_status.args[3] = x3;
    lk_boot_status.exception_level = exception_level;
    lk_boot_status.sctlr = sctlr;
    lk_boot_status.image_base = (lk_uptr)__image_start;
    lk_boot_status.image_size = (lk_uptr)__image_end - (lk_uptr)__image_start;
    lk_cpu_log_info("entry");
    lk_hardware_probe(&hardware);
    (void)lk_platform_hardware_known(&hardware);
    probe_mark(5);
    lk_u64 smp_ticks = trace_phase(0, 0);
    lk_smp_boot(hardware.cpu_status ? 0 : hardware.pes, &smp_result);
    probe_mark(6);
    (void)trace_phase("boot.smp_us", smp_ticks);
    if (smp_result.requested && lk_smp_handoff(&smp_result, main_continue))
        lk_puts("YukinoXNU: main CPU handoff refused; keeping entry CPU\n");
    main_continue();
}

static _Noreturn void main_continue(void)
{
    probe_mark(7);
    lk_u64 exception_level = lk_boot_status.exception_level;
    lk_u64 runtime_sctlr = lk_cpu_enable_icache(exception_level);
    lk_cpu_log_info("main");
    /* Discover exclusions before allocating any XNU RAM. */
    inspect_fdt(lk_boot_status.args[0]);
    probe_mark(12);
    /* Console ownership and first paint precede optional CPU reporting. */
    lk_puts(exception_level == 2 ? "YukinoXNU: entered at EL2\n" : "YukinoXNU: entered at EL1\n");
    lk_puts((runtime_sctlr & (1U << 12)) ? "YukinoXNU: cache I=on" : "YukinoXNU: cache I=off");
    lk_puts((runtime_sctlr & 4) ? " D=on" : " D=off");
    lk_puts((runtime_sctlr & 1) ? " MMU=on\n" : " MMU=off\n");
    lk_debug_event("cpu.runtime_sctlr", runtime_sctlr);
    report_hardware();
    report_last_pstore();
#ifdef LK_DIAGNOSTIC_PSTORE_HALT
    lk_puts("YukinoXNU: pstore diagnostic halt; reset the device\n");
    for (;;) {
#if defined(__aarch64__)
        __asm__ volatile("wfe");
#endif
    }
#endif
    if (smp_result.requested) lk_smp_report(&smp_result);
#ifdef LK_PLATFORM_SECURE_RNG
    struct lk_secure_rng_config firmware_rng;
    if (lk_platform_secure_rng_config(&boot_tree, &firmware_rng) ||
        lk_secure_rng_configure(&firmware_rng))
        lk_puts("YukinoXNU: firmware entropy unavailable\n");
#endif
#ifdef LK_DIAGNOSTIC_RNG
    struct lk_secure_rng_config rng_cfg;
    struct lk_secure_rng_report rng_result;
    lk_puts("YukinoXNU: firmware RNG probe starting\n");
    if (lk_platform_secure_rng_config(&boot_tree, &rng_cfg)) {
        lk_puts("YukinoXNU: firmware RNG probe REFUSED: FDT protocol mismatch\n");
    } else {
        int rng_status = lk_secure_rng_probe(&rng_cfg, &rng_result);
        lk_puts(rng_status ? "YukinoXNU: firmware RNG probe FAIL stage=" : "YukinoXNU: firmware RNG probe PASS stage=");
        lk_putdec(rng_result.stage); lk_puts(" bytes="); lk_putdec(rng_result.bytes);
        lk_puts(" calls="); lk_putdec(rng_result.calls);
        if (rng_result.error) { lk_puts(" status="); lk_puthex(rng_result.error); }
        lk_puts("\n");
    }
#endif
#ifdef LK_DIAGNOSTIC_IRQ
    struct lk_xnu_profile irq_profile = {0};
    struct lk_xnu_io irq_io;
    struct lk_gic_test irq_result;
    lk_platform_xnu_profile(&irq_profile);
    lk_puts("YukinoXNU: Group1 virtual timer IRQ test starting\n");
    if (!irq_profile.resources || irq_profile.resources(&boot_tree, &irq_io)) {
        lk_puts("YukinoXNU: IRQ test refused: platform resources unavailable\n");
    } else {
        int irq_status = lk_gic_timer_test(irq_io.gicd, irq_io.gicr, LK_VIRTUAL_TIMER_IRQ, &irq_result);
        lk_puts(irq_status == -2 ? "YukinoXNU: IRQ test REFUSED stage=" :
                irq_status ? "YukinoXNU: IRQ test FAIL stage=" : "YukinoXNU: IRQ test PASS stage=");
        lk_putdec(irq_result.stage); lk_puts(" intid="); lk_putdec(irq_result.intid);
        lk_puts(" gicr="); lk_puthex(irq_result.redistributor);
        lk_puts(" elapsed_us="); lk_putdec(irq_result.elapsed_us);
        lk_puts(" counter_hz="); lk_putdec(irq_result.frequency);
        lk_puts(" gicd_ctlr="); lk_puthex(irq_result.distributor); lk_puts("\n");
        if (irq_status) {
            lk_puts("YukinoXNU: IRQ detail="); lk_putdec(irq_result.detail);
            lk_puts(" group="); lk_puthex(irq_result.group);
            lk_puts(" priority="); lk_puthex(irq_result.priority);
            lk_puts(" config="); lk_puthex(irq_result.config);
            lk_puts(" enabled="); lk_puthex(irq_result.enabled);
            lk_puts(" pmr="); lk_puthex(irq_result.pmr); lk_puts("\n");
        }
        unsigned char irq_seed[LK_ENTROPY_SEED_SIZE];
        lk_u64 granules;
        __asm__ volatile("mrs %0, id_aa64mmfr0_el1" : "=r"(granules));
        lk_puts("YukinoXNU: XNU preflight MMFR0="); lk_puthex(granules);
        lk_puts(lk_entropy_seed(irq_seed) ? " hardware_entropy=unavailable\n" : " hardware_entropy=ready\n");
        lk_entropy_clear(irq_seed);
    }
#endif
    /* lk_xnu_arch_check() and the handoff protocol require SCTLR.M=C=0. */
    lk_cpu_mmu_disable(lk_boot_status.exception_level);
    lk_boot_status.stage = LK_STAGE_PREPARING_XNU;
    if (lk_boot_status.memory_status) {
        xnu_boot = (struct lk_xnu_boot){.status = LK_XNU_NO_MEMORY,
            .unavailable = "Boot memory ownership unavailable"};
    } else {
        struct lk_memory_range initrd = {lk_boot_status.initrd_start,
            lk_boot_status.initrd_end - lk_boot_status.initrd_start};
        struct lk_memory_range source = lk_xnu_embedded_payload();
        int embedded = source.size != 0;
        if (!embedded) source = initrd;
        lk_puts(embedded ? "YukinoXNU: XNU source=embedded bytes=" : "YukinoXNU: XNU source=initrd bytes=");
        lk_putdec(source.size); lk_puts("\n");
#ifdef LK_DEBUG
        lk_puts("YukinoXNU: bootloader initrd bytes="); lk_putdec(initrd.size);
        /* Only inspect an eight-byte prefix inside an actual RAM bank.
         * This is format evidence, never an unbounded dump or a magic scan. */
        for (lk_u32 i = 0; i < memory_map.bank_count && initrd.size >= 8; ++i) {
            if (!lk_memory_range_contains(&memory_map.banks[i], &initrd)) continue;
            lk_u32 low, high;
            if (!lk_probe_read32((const volatile lk_u32 *)(lk_uptr)initrd.base, &low) &&
                !lk_probe_read32((const volatile lk_u32 *)(lk_uptr)(initrd.base + 4), &high)) {
                lk_puts(" head_le="); lk_puthex(((lk_u64)high << 32) | low);
            }
            break;
        }
        lk_puts("\n");
#endif
        unsigned char seed[LK_ENTROPY_SEED_SIZE];
        int seed_status = source.size ? lk_entropy_seed(seed) : -1;
#if defined(LK_XNU_BOOTSTRAP) && defined(LK_DEBUG)
        const struct lk_xnu_trace_config trace = {
            .callback = (lk_uptr)xnu_early_trace,
            .code = {(lk_uptr)__image_start, (lk_uptr)__core_end - (lk_uptr)__image_start},
            .framebuffer = {framebuffer_console.framebuffer.base, framebuffer_console.framebuffer.size},
        };
#endif
        const struct lk_xnu_environment env = {
            .actual_ram = hardware.dram_status ? 0 : hardware.dram.bytes,
#ifdef LK_XNU_ROOT_PARTITION
            .root_partition=LK_XNU_ROOT_PARTITION,
#endif
#ifdef LK_DISPLAY_DPI
            .display_dpi=LK_DISPLAY_DPI,
#endif
#ifdef LK_DISPLAY_CANVAS_WIDTH
            .canvas_width=LK_DISPLAY_CANVAS_WIDTH,
            .canvas_height=LK_DISPLAY_CANVAS_HEIGHT,
            .canvas_dpi=LK_DISPLAY_CANVAS_DPI,
#endif
            .boot_affinity = lk_xnu_arch_affinity(), .smp = &smp_result,
            .counter_frequency = counter_frequency, .tree = &boot_tree,
            .random_seed = seed_status ? 0 : seed,
            .framebuffer = lk_boot_status.framebuffer_status == 1 ? &framebuffer_console.framebuffer : 0,
#if defined(LK_XNU_BOOTSTRAP) && defined(LK_DEBUG)
            .trace = &trace,
#endif
        };
        lk_xnu_prepare(&memory_map, source, &env, &xnu_boot);
        lk_entropy_clear(seed);
        /* Bring-up: the kernel derives its physical window from these values,
         * so record exactly what was handed over. */
        lk_puts("YukinoXNU: xnu phys="); lk_puthex(xnu_boot.physical_base);
        lk_puts(" vbase="); lk_puthex(xnu_boot.virtual_base);
        lk_puts(" size="); lk_puthex(xnu_boot.size);
        lk_puts(" alloc="); lk_puthex(xnu_boot.allocation_size);
        lk_puts(" mem="); lk_puthex(xnu_boot.memory_size);
        lk_puts(" ram="); lk_puthex(env.actual_ram);
        lk_puts(" fb="); lk_puthex(env.framebuffer ? env.framebuffer->base : 0);
        lk_puts(" fmt="); lk_putdec(env.framebuffer ? env.framebuffer->format : 0);
        lk_puts(" st="); lk_putdec(lk_boot_status.framebuffer_status);
        lk_puts("\n");
    }
    lk_boot_status.candidate_base = xnu_boot.physical_base;
    lk_boot_status.candidate_size = xnu_boot.size;
    lk_boot_status.usable_bytes = memory_map.total_usable;
    lk_boot_status.reserved_ranges = memory_map.reserved_count;
    lk_debug_event("xnu.prepare.status", (lk_u64)xnu_boot.status);
#ifdef LK_DIAGNOSTIC_DISPLAY
    if (native_present_needed) {
        lk_simplefb_flush(&framebuffer_console);
        lk_debug_event("display.console.frames", console_frames);
    }
#endif
    if ((lk_boot_status.framebuffer_status == 1 || lk_boot_status.framebuffer_status == 4) && counter_frequency) {
        /* Snapshot before reporting: these extra output lines are not included. */
        struct lk_fb_stats stats = framebuffer_console.stats;
        lk_u64 elapsed = lk_cpu_ticks_to_us(lk_cpu_ticks() - boot_ticks, counter_frequency);
        lk_puts("YukinoXNU: console us: draw="); lk_putdec(lk_cpu_ticks_to_us(stats.render_ticks, counter_frequency));
        lk_puts(" clear="); lk_putdec(lk_cpu_ticks_to_us(stats.clear_ticks, counter_frequency));
        lk_puts(" scroll="); lk_putdec(lk_cpu_ticks_to_us(stats.scroll_ticks, counter_frequency));
        lk_puts(" present="); lk_putdec(lk_cpu_ticks_to_us(stats.present_ticks, counter_frequency));
        lk_puts("\nYukinoXNU: console submits="); lk_putdec(stats.present_calls);
        lk_puts(" first_frame_us=");
        if (first_frame_us) lk_putdec(first_frame_us); else lk_puts("unobserved");
        lk_puts(" startup_us="); lk_putdec(elapsed); lk_puts("\n");
        lk_debug_event("console.counter_hz", counter_frequency);
    }
#ifdef LK_DEBUG
    int pstore_status = lk_pstore_console_check(lk_log_record.text, lk_log_record.length);
    lk_debug_event("pstore.readback.status", (lk_u64)pstore_status);
    /* Redundant recovery frames are for corruption/faults, not every boot. */
    if (pstore_status == -2) lk_log_debug_snapshot();
#endif
    /* Pearl: the bit-bang preload cannot reproduce the stock hardware-SPI
     * download (the controller's DLM hardware CRC never matches the image
     * golden no matter how the SRAM is verified, lkkeep4..11), and a
     * bootloader reset here kills the firmware the stock boot chain already
     * loaded correctly.  Novatek firmware lives in SRAM and survives the
     * warm reboot through fastboot, so leave the controller alone: whatever
     * stock LK/vendor boot loaded keeps running and the kernel reads
     * reports directly in keep mode. */
#if 0 && DEVICE_XIAOMI_PEARL
    extern void lk_pearl_touch_preload(void);
    lk_pearl_touch_preload();
#endif
    /* Republish the previous boot's tail at the very end of LK output so a
     * hung handoff leaves the breadcrumbs visible next to the XNU banner. */
    report_last_pstore();
    boot_entries[0] = (struct lk_memu_entry){.name = "Android",
        .kernel_present = lk_pearl_android_present(),
        .boot = lk_pearl_android_enter, .context = (void *)boot_tree.data};
    boot_entries[1] = (struct lk_memu_entry){.name = "iOS",
        .unavailable = xnu_boot.unavailable,
        .kernel_present = xnu_boot.status != LK_XNU_NO_KERNEL,
        .boot = boot_ios, .context = &xnu_boot};
    boot_entries[2] = (struct lk_memu_entry){.name = "Advanced",
        .action = open_advanced, .context = &boot_menu};
    advanced_entries[0] = (struct lk_memu_entry){.name = "Debug Mode",
        .action = toggle_debug_mode};
    advanced_entries[1] = (struct lk_memu_entry){.name = "Android",
        .kernel_present = lk_pearl_android_present(),
        .boot = lk_pearl_android_enter, .context = (void *)boot_tree.data};
    advanced_entries[2] = (struct lk_memu_entry){.name = "Recovery",
        .boot = lk_pearl_android_recovery_enter,
        .context = (void *)boot_tree.data};
    advanced_entries[3] = (struct lk_memu_entry){.name = "Power off",
        .boot = lk_pearl_power_off};
    advanced_entries[4] = (struct lk_memu_entry){.name = "Back",
        .action = close_advanced, .context = &boot_menu};
    if (lk_memu_open(&boot_menu, boot_entries, 3)) lk_halt();
    /* Boot the selected ready entry after ten seconds without a key press;
     * any key restarts the interval. */
    boot_menu.auto_boot_seconds = 10;
    /* Normal boot and watchdog recovery return to Android. iOS remains a
     * manual selection on the same menu. */
    boot_menu.selected = 1;
    if ((lk_boot_status.framebuffer_status == 1 ||
         lk_boot_status.framebuffer_status == 4) && framebuffer_console.pixels) {
        /* The graphical menu owns the framebuffer. No deferred console scroll
         * may repaint over it, and the bottom key hints stay resident: no
         * idle callback is installed for this menu.  The prepare hook attaches
         * future log output only after key init, so the first visible frame is
         * the selector, not the boot log. */
        boot_menu.prepare = attach_live_console;
        boot_menu.prepare_context = &framebuffer_console;
#if LK_TEXT_MENU
        boot_menu.render = 0;
        boot_menu.render_context = 0;
        boot_menu.idle = menu_idle;
        boot_menu.idle_context = &framebuffer_console;
#else
        boot_menu.render = render_miuix;
        boot_menu.render_context = &framebuffer_console;
        boot_menu.idle = 0;
#endif
    } else {
        boot_menu.idle = menu_idle;
        boot_menu.idle_context = &framebuffer_console;
    }
    lk_boot_status.stage = LK_STAGE_MENU;
    lk_debug_event("menu.stage", lk_boot_status.stage);
    lk_memu_run(&boot_menu);
}
