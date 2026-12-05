#pragma once

/* Fixed non-cacheable firmware arena. LK must exclude it from XNU RAM before
 * the Mali driver maps it; mapping an address alone does not allocate RAM. */
#define PEARL_GPU_MEMORY_BASE  0x330000000ULL
#define PEARL_GPU_MEMORY_END   0x33C000000ULL
#define PEARL_GPU_MEMORY_BYTES (PEARL_GPU_MEMORY_END - PEARL_GPU_MEMORY_BASE)
#define PEARL_GPU_MEMORY_PROPERTY "pearl-gpu-memory"
