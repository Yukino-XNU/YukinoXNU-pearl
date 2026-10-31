#pragma once

/* Private, optional sidecar in our reserved boot-args page. Apple boot_args
 * stays unchanged. All mappings are temporary 32 MiB bootstrap blocks. */
/* The capsule must sit before the ADT (offset 4096) and after the boot_args
 * structure (736 bytes). Keep it in the last aligned slot below the ADT: the
 * kernel's early bootstrap writes near the start of boot_args and was
 * clobbering the MAGIC at 768, which made every later mark skip silently. */
#define LK_XNU_TRACE_OFFSET 3896
#define LK_XNU_TRACE_MAGIC 0x31524354584b5559
#define LK_XNU_TRACE_BLOCK 0x2000000
#define LK_XNU_TRACE_MAX 4
#define LK_XNU_TRACE_HEADER 40
#define LK_XNU_TRACE_SIZE 104

#ifndef __ASSEMBLER__
#include <lk/memory_map.h>
struct lk_xnu_trace_config {
    lk_u64 callback;
    struct lk_memory_range code, framebuffer, io;
};
/* The callback must be freestanding, general-register-only, position independent
 * and confined to code/framebuffer/io. No FDT, allocator or persistent sink. */
int lk_xnu_trace_build(void *, const struct lk_xnu_trace_config *,
                       const struct lk_memory_map *, struct lk_memory_range, lk_u64);
void yukino_trace_begin(const void *);
void yukino_trace_stage(unsigned);
void yukino_trace_values(unsigned, lk_u64, lk_u64, lk_u64);
int yukino_trace_active(void);
int yukino_trace_translation(lk_u64, lk_u64, unsigned, int);
void yukino_trace_fault_enter(void);
void yukino_trace_fault_leave(void);
void yukino_trace_disable(void);
void yukino_trace_putc(char);
#endif
