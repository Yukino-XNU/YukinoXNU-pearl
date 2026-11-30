# xaga Mali-G610 route imported into Pearl (2026-11-30)

Reference commits from `lizi600jin/hakios-xaga`:

- `289aad7` GPU: Mali-G610 runs Vulkan and Metal on XNU
- `fa89909` GPU: publish the userspace half
- `c92647e` GPU: history and the firmware-header rule

This note maps that route onto Pearl's existing GPU stack. It is a port map, not
a second source of truth: the reference implementation stays in the xaga tree.

## What xaga published

| xaga file | Role | Pearl counterpart |
| --- | --- | --- |
| `tree/mtk/mt6895/drivers/gpu/hakios.mali610.c` | GPUEB power, CSF firmware, MMU, CSG/CS, submit, syncobj | `application/gpu/pearl_native.cpp`, `devices/mediatek/xiaomi-pearl/xnu_csf.c` |
| `tree/mtk/mt6895/drivers/gpu/hakios.mali610.cpp` | Panthor UAPI UserClient | `application/gpu/pearl_native.cpp` ioctl surface |
| `tree/mtk/mt6895/drivers/gpu/MiniIOMobileFramebuffer.cpp` | swap queue, layers, scanout | `devices/mediatek/xiaomi-pearl/xnu_display.c`, `PearlSurface.cpp` |
| `tree/userland/gpu/darwin-drm/drm_darwin.c` | `drmIoctl` → `IOConnectCallStructMethod` | not yet imported |
| `tree/userland/gpu/vulkan/vk_test.c` | minimal Vulkan/PanVK probe | not yet imported |
| `tree/userland/gpu/metal/HakiosMetalPlugin.mm` | Metal device/runtime bridge | `build/pearl-metal/Plugin.mm` + pinned frontend |

## The five fixes, and whether they apply to Pearl

1. **`mrs ctr_el0` at EL0.** XNU sets `SCTLR_EL1.UCI` but not `UCT`; EL0 may
   execute `DC CIVAC` but may not read `CTR_EL0`. This applies to Pearl's pinned
   Metal frontend, which had the same read. Fixed in
   `build/pearl-metal/0002-userspace-cache-line-size.patch` (kernel asks
   `hw.cachelinesize`, falls back to 64). `application/gpu/pearl_native.cpp`
   runs at EL1, so its `mrs ctr_el0` is valid and is not changed.
2. **`_MTLDevice` instance size hardcoded.** Pearl's `build/pearl-metal/Plugin.mm`
   does not check the size. Keep it that way; if a future bridge imports the
   check, use a range (256..2048), not 536.
3. **Absolute `timeout_nsec`.** Pearl's runtime API takes an explicit wait budget
   and has no `drmSyncobjWait` shim. Re-check this when `drm_darwin.c` is
   imported: pass `INT64_MAX` and `<= 0` through unchanged, and use `ETIME`.
4. **`queue_submits.count > 16`.** Pearl's `groupSubmit()` submits one queue at a
   time, so the array limit does not exist. If the Panthor UAPI is widened to the
   array form, use 64 rather than 16.
5. **hakid has no `MKDIR`.** Pearl installs GPU payloads through
   `application/gpu/pearl_gpu_install.c` and the HFSX builder, not hakid. Not
   applicable.

## Firmware-header rule

Vendor firmware headers are generated, not committed. Pearl already follows this:
`mali_csffw.bin` is hash-pinned by `build/prepare-pearl-csf.py` and embedded at
build time. Do not add a generated `hakios.mali610_fw.h` to the tree.

## Next steps

1. Import `drm_darwin.c` and `vk_test.c` into `build/pearl-gpu/xaga/` with a
   Pearl build wrapper; run them against the existing `HakiosMali610`-equivalent
   UserClient before touching scanout.
2. Only after Vulkan clear/readback passes on Pearl, evaluate
   `MiniIOMobileFramebuffer.cpp` against the working display path. The current
   display/GPU path stays authoritative until then.
3. Keep `metal_render_smoke` as the acceptance test: full render pass, not just
   `vkCmdClearColorImage`.
