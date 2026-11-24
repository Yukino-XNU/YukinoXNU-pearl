---
title: LK2nd
description: Menu, display, input, MMU and XNU handoff in the Yukino-XNU custom LK2nd.
---

# LK2nd

<div class="yx-device-head">
  <span class="yx-status verified">Verified</span>
  <span class="yx-meta">application/ · simplefb · memu · xnu</span>
</div>

LK2nd is the early boot environment maintained by Yukino-XNU itself. It is not a configuration wrapper around the vendor LK, nor is it UniXNU's BootShim.

## Modules

The LK2nd modules in `device.mk` include:

| Module | Purpose |
| --- | --- |
| `runtime` | Base runtime |
| `fdt` | Device tree reading and node publishing |
| `memory` | Early memory plan |
| `entropy` | Random numbers and secure boot assistance |
| `pstore` | Crash and log persistence |
| `log` | LK2nd logging |
| `cpu` | CPU, exceptions and MMU |
| `font` / `simplefb` | Text and framebuffer console |
| `memu` | Boot menu |
| `spmi` | PMIC access |
| `xnu` | XNU handoff |

The source files are in `application/` and `devices/mediatek/xiaomi-pearl/device.mk`.

## Boot menu

Current menu behavior:

- Android is selected by default, with a 10-second countdown.
- Manually selecting iOS enters XNU.
- Advanced options are determined by the current implementation.
- Display and touch are available during the LK2nd stage.

The menu does not wait indefinitely when nothing is selected. When the countdown ends, the default item is entered.

## Display and console

LK2nd uses the simplefb console:

- Panel 1080×2460.
- The text area is calculated from the current font and line height.
- Burst logs are coalesced into one refresh to reduce per-line scrolling cost.
- The framebuffer uses a Normal Non-cacheable mapping to reduce the scrolling cost of Device memory accesses.

MMU and cache state must be restored before the XNU handoff. The current entry requires `SCTLR.M=0`, `C=0`.

## Input

- Touch: Novatek; firmware is loaded and touch points are mapped during the LK2nd stage.
- Buttons: physical keys such as volume and power.
- Input events are used for menu navigation and confirmation.

Touch and the XNU stage share the same coordinate and power policy

## XNU handoff

LK2nd is responsible for:

- Preparing the FDT, memory reserved regions and framebuffer information.
- Placing the XNU payload in a loadable location.
- Disabling the MMU and caches.
- Jumping to the XNU entry point.

On failure, read the LK2nd log, pstore and early-stage markers in the framebuffer first.

## Boundaries

- Android chain boot is verified. The recovery path is not a current commitment.
- LK2nd does not implement a full GPU or Wi-Fi stack.
- LK2nd is not responsible for user space, dyld or SpringBoard.
- The menu and advanced options may change during bring-up and are not treated as a stable ABI.

## Related pages

- [Boot chain](/en/architecture/boot-chain)
- [Memory](/en/architecture/memory)
