---
title: Boot chain
description: The six-layer Yukino-XNU boot chain from the Android bootloader to iOS user space.
---

# Boot chain

Yukino-XNU does not use OpenCore or UEFI. It places its own LK2nd in the kernel area of an Android boot v4 image and the XNU payload in the ramdisk area. The device bootloader starts the boot partition, LK2nd takes over display, input and the menu, then hands XNU to the kernel.

The current device verification path is Pearl running iOS 16.7.16 user space. macOS is the long-term goal of the same XNU bring-up and has not been verified on device.

## Boot chain diagram

<div class="yx-flow" role="group" aria-label="Yukino-XNU boot chain from the Android bootloader to iOS user space">
  <div class="yx-flow-node">
    <span class="yx-flow-layer">01 · BOOTLOADER</span>
    <strong>Android bootloader</strong>
    <small>Reads the boot partition of the current slot</small>
  </div>
  <div class="yx-flow-edge"><span>boot_a / boot_b</span></div>
  <div class="yx-flow-node">
    <span class="yx-flow-layer">02 · BOOT IMAGE</span>
    <strong>Android boot v4</strong>
    <small>kernel: LK2nd · ramdisk: XNU payload · vendor_boot stays stock</small>
  </div>
  <div class="yx-flow-edge"><span>jump to LK2nd</span></div>
  <div class="yx-flow-node">
    <span class="yx-flow-layer">03 · LK2nd</span>
    <strong>LK2nd boot environment</strong>
    <small>Display, touch, buttons, serial, boot menu, Android chainload</small>
  </div>
  <div class="yx-flow-edge"><span>select iOS</span></div>
  <div class="yx-flow-node">
    <span class="yx-flow-layer">04 · HANDOFF</span>
    <strong>LK2nd XNU handoff</strong>
    <small>boot_args, ADT, framebuffer, payload validation, M=C=0</small>
  </div>
  <div class="yx-flow-edge"><span>lk_xnu_jump</span></div>
  <div class="yx-flow-node">
    <span class="yx-flow-layer">05 · KERNEL</span>
    <strong>Patched XNU</strong>
    <small>IOKit, BSD, platform drivers, UFS root volume</small>
  </div>
  <div class="yx-flow-edge"><span>mount iosroot / launchd</span></div>
  <div class="yx-flow-node is-final">
    <span class="yx-flow-layer">06 · USERLAND</span>
    <strong>iOS user space</strong>
    <small>HFSX root → launchd → SpringBoard</small>
  </div>
</div>

::: info Android branch
The LK2nd menu also provides Android chainload. When Android is selected, LK2nd enters the stock Android kernel and vendor_boot, without entering XNU.
:::

## Six layers

| Layer | Implementation | Output and handoff |
| --- | --- | --- |
| 1. Bootloader | Android bootloader | Reads the boot partition of the current slot |
| 2. Boot image | Android boot v4 | LK2nd as kernel, XNU payload as ramdisk |
| 3. LK2nd | C and AArch64 assembly under `application/` | Display, input, menu, Android chainload |
| 4. Handoff | `application/xnu/` | `boot_args`, ADT, payload validation, jump |
| 5. Kernel | Patched native XNU | IOKit, BSD, device drivers, root volume |
| 6. Userland | HFSX `iosroot` | launchd, SpringBoard, iOS 16.7.16 user space |

## Project composition

| Part | Implementation | Location |
| --- | --- | --- |
| LK2nd | C + AArch64 assembly | `application/` |
| XNU | Apple XNU sources + local patches | `xnu/`, `devices/mediatek/*/xnu/` |
| Build | Python 3 + GNU make + shell | `build/` |
| iOS user space | iOS 16.7.16 HFSX root | `iosroot` |
| Documentation | VitePress + Markdown | `site/` |

## Suggested reading

Read these files in boot order to understand the actual implementation:

1. `build/pack-boot-v4.py`: Android boot v4 header, kernel, ramdisk and vendor_boot handling.
2. `build/pack-xnu.py`: XNU payload container and boot argument packaging.
3. `application/main.c`: LK2nd entry, memory plan, menu and XNU preparation.
4. `application/xnu/prepare.c`: `boot_args`, ADT, framebuffer and payload validation.
5. `application/xnu/entry.S`: EL1 / EL2 jump into XNU.
6. `application/memu/android.c`: Android chainload.
7. `application/xnu/kernel_*.c`: XNU platform drivers, UFS, framebuffer and surface paths.
8. `build/prepare-ios-root.py`: iOS root volume preparation.

## Boot v4 details

`build/pack-boot-v4.py` builds the image from the original header and `vendor_boot` captured on the device:

- Preserve `os_version`, cmdline and reserved fields from the original header page.
- Rewrite `kernel_size`, `ramdisk_size`, `header_version`, `header_size` and `signature_size`.
- Use LK2nd as the kernel and the XNU payload as the ramdisk.
- Keep the `vendor_boot` DT table unchanged.
- Do not copy or forge AVB signatures.

These are local packaging rules. They do not bypass secure boot or the verification chain.

## Evidence boundaries

The boot chain is marked "Verified" based on:

- Actual device output from the LK2nd menu and display.
- Device logs showing XNU reaching launchd and SpringBoard.
- CDC console output, screenshots and the XNU console ring.

A successful boot does not mean GPU composition, Wi-Fi, wallpaper or daily stability are solved. See [Devices](/en/devices/) for subsystem status.

## Related pages

- [Build](/en/guide/building)
- [Booting](/en/guide/booting)
- [LK2nd](/en/architecture/lk2nd)
- [XNU](/en/architecture/xnu)
- [Memory](/en/architecture/memory)
- [Debugging](/en/guide/debugging)
