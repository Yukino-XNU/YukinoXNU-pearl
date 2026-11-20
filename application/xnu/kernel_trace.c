#include <lk/xnu_trace.h>
#include <kern/processor.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>
#include <mach/vm_types.h>
/* Kernel-side helpers used by the post-teardown sink. */

/* The original boot-args page, including our sidecar, remains reserved. Apple's
 * later const_boot_args copy contains only the public 736-byte structure. */
static volatile lk_u64 *trace;
/* The fatal assembly vector must not dereference boot_args or the bad stack. */
/* File-backed early DATA, independent of late zero-fill/BSS placement. */
volatile lk_u64 yukino_trace_fault_capsule[3] = {0, 0, ~(lk_u64)0};
extern const unsigned char yukino_trace_vectors[];
static lk_u64 saved_vbar;
static int fault_vectors_active;

int yukino_trace_active(void)
{
    return yukino_trace_fault_capsule[0] != 0;
}

void yukino_trace_values(unsigned stage, lk_u64 a, lk_u64 b, lk_u64 c)
{
    void (*callback)(lk_u64, lk_u64, lk_u64, lk_u64) =
        (void *)(lk_uptr)yukino_trace_fault_capsule[0];
    if (callback) callback(stage, a, b, c);
}

/* AT checks translation, permissions and MAIR attributes without issuing a
 * load/store to the device. PAR uses a 4 KiB PA field even for 16 KiB pages. */
int yukino_trace_translation(lk_u64 va, lk_u64 pa, unsigned attributes, int write)
{
    lk_u64 par;
    if (write) __asm__ volatile("at s1e1w, %1\n\tisb\n\tmrs %0, par_el1" : "=r"(par) : "r"(va) : "memory");
    else __asm__ volatile("at s1e1r, %1\n\tisb\n\tmrs %0, par_el1" : "=r"(par) : "r"(va) : "memory");
    const lk_u64 mask = 0x000ffffffffff000ULL;
    if ((par & 1) || (par & mask) != (pa & mask) ||
        (attributes <= 255 && (par >> 56) != attributes)) {
        yukino_trace_values(0xfc, va, pa, par);
        return -1;
    }
    return 0;
}

void yukino_trace_fault_enter(void)
{
    if (!yukino_trace_active() || fault_vectors_active) return;
    __asm__ volatile("mrs %0, vbar_el1" : "=r"(saved_vbar));
    __asm__ volatile("msr vbar_el1, %0\n\tisb" :: "r"(yukino_trace_vectors) : "memory");
    fault_vectors_active = 1;
}

void yukino_trace_fault_leave(void)
{
    if (!fault_vectors_active) return;
    __asm__ volatile("msr vbar_el1, %0\n\tisb" :: "r"(saved_vbar) : "memory");
    fault_vectors_active = 0;
}

/* Bring-up radar: a tiny ring in the reserved pstore window (physical, never
 * reused by the kernel image). The capsule path dies silently once the early
 * bootstrap touches it, so record stages here as well; LK reads this back
 * after a forced reset. Layout: [magic, count, stage...]. */
/* Android pstore console zone from the live DT:
 *   ramoops.mem_address=0x48090000  mem_size=0xe0000
 *   console_size=0x40000 -> console zone at 0x48120000
 * A valid persistent_ram_buffer there is exposed after the next boot as
 * /sys/fs/pstore/console-ramoops-0, which is readable without root. Writing
 * the stage stream here survives the point where LK's trace is disabled. */
/* Physical console zone from the device configuration; absent means the
 * device does not publish one and the stage log stays disabled. */
#ifndef YUKINO_PSTORE_CONSOLE
#define YUKINO_PSTORE_CONSOLE 0ULL
#endif
#define YUKINO_PSTORE_BASE   (YUKINO_PSTORE_CONSOLE)
#define YUKINO_PSTORE_LIMIT  0x40000U
#define YUKINO_PSTORE_SIG    0x43474244U  /* "DBGC" */

/* The identity alias is valid only during the single-CPU bootstrap. Install
 * an I/O mapping before native console takeover, well before a secondary's
 * broadcast TLB invalidation can retire a cached identity translation. */
static volatile unsigned char *pstore_base =
    (volatile unsigned char *)(lk_uptr)YUKINO_PSTORE_BASE;
static unsigned pstore_busy;
static unsigned pstore_runtime_prepared;
static int trace_characters = 1;

void yukino_pstore_init(void)
{
    extern vm_offset_t ml_io_map_wcomb(vm_offset_t, vm_size_t);
    if (!YUKINO_PSTORE_BASE) return;
    if (__atomic_exchange_n(&pstore_runtime_prepared, 1, __ATOMIC_ACQUIRE)) return;
    /* A failed mapping disables this diagnostic sink. It must never restore
     * a physical alias after the bootstrap translation has been retired. */
    __atomic_store_n(&pstore_base, 0, __ATOMIC_RELEASE);
    vm_offset_t mapped = ml_io_map_wcomb(YUKINO_PSTORE_BASE, YUKINO_PSTORE_LIMIT);
    __atomic_store_n(&pstore_base, (volatile unsigned char *)mapped, __ATOMIC_RELEASE);
}

static int yukino_pstore_enabled(void)
{
    return YUKINO_PSTORE_CONSOLE != 0;
}

/* The kernel writes with the D-cache enabled: without an explicit clean the
 * record never reaches DRAM, and the reboot drops it, so the next boot finds
 * no valid buffer. */
static void yukino_dcache_clean(unsigned long addr, unsigned long len)
{
    unsigned long a = addr & ~63UL;
    unsigned long end = (addr + len + 63UL) & ~63UL;
    for (; a < end; a += 64UL)
        __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

/* Best effort and bounded, including recursive panic/IRQ logging. Shared by
 * stage breadcrumbs and the IOCPU observer so their size updates cannot race.
 * No allocation, scheduler calls or waiting for another CPU while appending. */
void yukino_pstore_append(const char *text, unsigned length)
{
    if (!yukino_pstore_enabled()) return;
    if (__atomic_exchange_n(&pstore_busy, 1, __ATOMIC_ACQUIRE)) return;
    volatile unsigned char *z = __atomic_load_n(&pstore_base, __ATOMIC_ACQUIRE);
    if (!z) goto out;
    volatile unsigned int  *sig   = (volatile unsigned int *)(z + 0);
    volatile unsigned int  *start = (volatile unsigned int *)(z + 4);
    /* LK report_last_pstore reads a 32-bit size at +8 and text at +12;
     * keep this layout in sync or the tail readback becomes garbage. */
    volatile unsigned int  *size  = (volatile unsigned int *)(z + 8);
    if (*sig != YUKINO_PSTORE_SIG) {
        *start = 0;
        *size = 0;
        *sig = YUKINO_PSTORE_SIG;
    }
    unsigned n = *size;
    if (n >= YUKINO_PSTORE_LIMIT - 13) goto out;
    if (length > YUKINO_PSTORE_LIMIT - 13 - n)
        length = YUKINO_PSTORE_LIMIT - 13 - n;
    for (unsigned i = 0; i < length; ++i) z[12 + n + i] = (unsigned char)text[i];
    z[12 + n + length] = 0;
    __asm__ volatile("dsb sy" ::: "memory");
    *size = n + length;
    if ((lk_uptr)z == YUKINO_PSTORE_BASE) {
        /* The runtime mapping is Normal-NC; only the cached early alias
         * needs cache maintenance. Clean the header and new text only. */
        yukino_dcache_clean((unsigned long)z + 12 + n, length + 1);
        yukino_dcache_clean((unsigned long)z, 12);
    } else {
        __asm__ volatile("dsb sy" ::: "memory");
    }
out:
    __atomic_store_n(&pstore_busy, 0, __ATOMIC_RELEASE);
}

static void yukino_pstore_stage(unsigned stage)
{
    static const char digits[] = "0123456789abcdef";
    char text[4] = {digits[(stage >> 4) & 15], digits[stage & 15], ' ', '\n'};
    yukino_pstore_append(text, sizeof(text));
}

extern volatile uint32_t yukino_cpu_stage[];
extern volatile int yukino_secondary_stage_target;
extern void pearl_boot_progress(int) __attribute__((weak));

void yukino_trace_stage(unsigned stage)
{
    int target = __atomic_load_n(&yukino_secondary_stage_target, __ATOMIC_ACQUIRE);
    if (target > 0 && target < 8 && (stage & 0xf0) == 0x90) {
        __atomic_store_n(&yukino_cpu_stage[target], stage, __ATOMIC_RELEASE);
        __asm__ volatile("dc cvac, %0" :: "r"((void *)&yukino_cpu_stage[target]) : "memory");
        __asm__ volatile("dsb sy" ::: "memory");
    }
    if (stage < 0x100) yukino_pstore_stage(stage);
    if (stage < 0x100 && pearl_boot_progress) {
        int progress = 0;
        if (stage >= 0xe0 && stage <= 0xe3) progress = 70;
        else if (stage >= 0x80 && stage < 0xa0) progress = 55;
        else if (stage >= 0x70 && stage < 0x80) progress = 45;
        else if (stage >= 0x60 && stage < 0x70) progress = 35;
        else if (stage >= 0x50 && stage < 0x60) progress = 25;
        else if (stage >= 0x40 && stage < 0x50) progress = 15;
        else if (stage >= 0x30 && stage < 0x40) progress = 10;
        else if (stage < 0x10) progress = 5;
        if (progress) pearl_boot_progress(progress);
    }
    if (!trace || trace[0] != LK_XNU_TRACE_MAGIC || trace[3] != 1 || !trace[1]) return;
    void (*callback)(lk_u64, lk_u64, lk_u64, lk_u64) = (void *)(lk_uptr)trace[1];
    callback(stage, 0, 0, 0);
}

/* One-shot ramoops probe with a fixed tag. Nothing else writes pstore in this
 * build, so a single reboot tells us whether the write/format is accepted. */
static void yukino_pstore_probe(void)
{
    if (!yukino_pstore_enabled()) return;
    /* The loader can place a larger image above the reserved ramoops zone.
     * Bootstrap TTBR0 then need not include that physical identity alias.
     * Check every page without touching it; runtime init will establish the
     * owned I/O mapping later even when the early sink is unavailable. */
    for (lk_u64 offset = 0; offset < YUKINO_PSTORE_LIMIT; offset += 16384) {
        lk_u64 address = YUKINO_PSTORE_BASE + offset;
        if (yukino_trace_translation(address, address, 256, 1)) {
            __atomic_store_n(&pstore_base, 0, __ATOMIC_RELEASE);
            return;
        }
    }
    volatile unsigned char *z = (volatile unsigned char *)(lk_uptr)YUKINO_PSTORE_BASE;
    static const char tag[] = "XNU-PROBE-PEARL\n";
    *(volatile unsigned int  *)(z + 0) = YUKINO_PSTORE_SIG;
    *(volatile unsigned int  *)(z + 4) = 0;
    *(volatile unsigned int *)(z + 8) = 0;
    yukino_dcache_clean((unsigned long)z, 12);
    yukino_pstore_append(tag, sizeof(tag) - 1);
}

/* Post-teardown channel: the capsule lives in boot_args, which the kernel's
 * linear window does not cover, and LK's code is unreachable once TTBR0 is
 * invalidated. So the capsule is copied into kernel memory and the callback
 * becomes this kernel-side sink, which maps the framebuffer with ml_io_map
 * (a normal device mapping, no aliasing) and draws one pixel per stage. */
static volatile lk_u64 yukino_capsule_copy[LK_XNU_TRACE_SIZE / 8];
static unsigned long yukino_fb_pa;      /* from boot_args->Video, valid early */
static unsigned long yukino_fb_stride;
static unsigned long yukino_fb_height;
static unsigned long yukino_kfb;
static unsigned long yukino_kstride;
static unsigned yukino_kcount;

/* Reason the sink is unavailable, reported on screen as 3c/3e/3f. */
static int yukino_kfail;

static void yukino_kernel_dot(void)
{
    if (!yukino_kfb) {
        extern PE_state_t PE_state;
        extern vm_offset_t ml_static_ptovirt(vm_offset_t);
        unsigned long base = 0, stride = 0, height = 0;
        /* PE_state.video is what the kernel itself was told about the panel;
         * the device tree node may already be out of reach here. */
        if (yukino_fb_pa && yukino_fb_stride && yukino_fb_height) {
            base = yukino_fb_pa;
            stride = yukino_fb_stride;
            height = yukino_fb_height;
        } else if (PE_state.video.v_baseAddr) {
            base = (unsigned long)PE_state.video.v_baseAddr & ~3UL;
            stride = (unsigned long)PE_state.video.v_rowBytes;
            height = (unsigned long)PE_state.video.v_height;
        }
        if (!base || !stride || !height) {
            DTEntry node; const void *value; unsigned size;
            unsigned field[3];
            static const char *names[3] = {"width", "height", "stride"};
            if (SecureDTLookupEntry(NULL, "/yukino-framebuffer", &node) != kSuccess) {
                yukino_kfail = 2; yukino_kfb = ~0UL; return;
            }
            if (SecureDTGetProperty(node, "reg", &value, &size) != kSuccess || size != 16) {
                yukino_kfail = 2; yukino_kfb = ~0UL; return;
            }
            memcpy(&base, value, 8);
            for (unsigned i = 0; i < 3; ++i) {
                if (SecureDTGetProperty(node, names[i], &value, &size) != kSuccess || size != 4) {
                    yukino_kfail = 2; yukino_kfb = ~0UL; return;
                }
                memcpy(&field[i], value, 4);
            }
            stride = field[2];
            height = field[1];
        }
        if (!base || !stride || !height) { yukino_kfail = 2; yukino_kfb = ~0UL; return; }
        vm_offset_t va = ml_static_ptovirt((vm_offset_t)base);
        if (!va) { yukino_kfail = 3; yukino_kfb = ~0UL; return; }
        yukino_kfb = (unsigned long)va;
        yukino_kstride = stride;
        yukino_kfail = 1;
    }
    if (yukino_kfb == ~0UL || yukino_kcount >= 200) return;
    volatile unsigned int *row = (volatile unsigned int *)(yukino_kfb + 8UL * yukino_kstride);
    row[yukino_kcount] = 0xffffffffU;
    __asm__ volatile("dc civac, %0" :: "r"(row + yukino_kcount) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
    yukino_kcount++;
}

static void yukino_kernel_callback(lk_u64 stage, lk_u64 a, lk_u64 b, lk_u64 c)
{
    (void)stage; (void)a; (void)b; (void)c;
    yukino_kernel_dot();
}

void yukino_trace_begin(const void *args)
{
    trace = (volatile lk_u64 *)((const unsigned char *)args + LK_XNU_TRACE_OFFSET);
    if (trace[0] != LK_XNU_TRACE_MAGIC || trace[3] != 1) trace = 0;
    if (trace && trace[1] && trace[2]) {
        yukino_trace_fault_capsule[0] = trace[1];
        yukino_trace_fault_capsule[1] = trace[2];
    }
    /* common_start has installed the normal thread-aware XNU vectors, but
     * no current thread exists yet. Keep fatal diagnostics stack independent
     * during early C initialization, restoring those vectors at takeover. */
    yukino_trace_fault_enter();
    /* boot_args->Video is the authoritative panel description at this point;
     * PE_state.video is only filled later by PE_init_platform(). */
    {
        const volatile lk_u64 *video =
            (const volatile lk_u64 *)((const unsigned char *)args + 40);
        yukino_fb_pa = video[0] & ~3ULL;
        yukino_fb_stride = video[2];
        yukino_fb_height = video[4];
    }
    yukino_pstore_probe();
    yukino_trace_stage(4);
}

/* Direct dot, callable from kernel code to prove the sink is still reachable
 * after the bootstrap mapping is torn down. */
void yukino_trace_dot(void)
{
    yukino_kernel_dot();
}

void yukino_trace_disable(void)
{
    yukino_pstore_init();
    trace_characters = 0;
    yukino_trace_stage(0x19);
    yukino_trace_fault_leave();
    yukino_trace_fault_capsule[0] = 0;
    yukino_trace_fault_capsule[1] = 0;
    /* Keep tracing across the teardown without keeping the bootstrap map:
     * copy the capsule into kernel memory and switch to the kernel-side sink,
     * which reaches the framebuffer through a normal ml_io_map mapping. */
    if (trace && trace[0] == LK_XNU_TRACE_MAGIC) {
        /* Build the kernel-side mapping while the LK callback still works, so
         * its success or failure can be reported on screen. */
        yukino_kernel_dot();
        yukino_trace_stage(yukino_kfail == 1 ? 0x3c :
            (yukino_kfail == 2 ? 0x3e : 0x3f));
        for (unsigned i = 0; i < LK_XNU_TRACE_SIZE / 8; ++i) {
            yukino_capsule_copy[i] = trace[i];
        }
        yukino_capsule_copy[1] = (lk_u64)(lk_uptr)&yukino_kernel_callback;
        yukino_capsule_copy[3] = 1;
        trace = yukino_capsule_copy;
    } else {
        trace = 0;
    }
}

/* Quiet handoff teardown: restore the normal exception vectors and drop the
 * trace sink without drawing the stage dot or moving the boot progress. */
void yukino_trace_disable_quiet(void)
{
    yukino_pstore_init();
    trace_characters = 0;
    yukino_trace_fault_leave();
    yukino_trace_fault_capsule[0] = 0;
    yukino_trace_fault_capsule[1] = 0;
    trace = 0;
}

void yukino_trace_putc(char ch)
{
    if (trace && trace_characters) yukino_trace_stage(0x100U | (unsigned char)ch);
}
