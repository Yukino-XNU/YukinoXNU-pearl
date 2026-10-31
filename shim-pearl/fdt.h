#pragma once
#include <stdint.h>

/* Read a u32/u64 (cell-size agnostic) property of /chosen. Returns 0 if absent. */
int fdt_chosen_u64(uintptr_t fdt, const char *prop, uint64_t *out);
void fdt_dump_touch(uintptr_t fdt);
void fdt_dump_bootinfo(uintptr_t fdt);
