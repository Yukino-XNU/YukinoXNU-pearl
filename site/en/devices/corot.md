---
title: Xiaomi 13T Pro / Redmi K60 Ultra
description: corot device configuration, SoC, display and current implementation boundaries for Yukino-XNU.
---

# Xiaomi 13T Pro / Redmi K60 Ultra

<div class="yx-device-head">
  <span class="yx-status wip">In progress</span>
  <span class="yx-meta">MT6985 · 1220×2712</span>
</div>

| Item | Value |
| --- | --- |
| Device | Xiaomi 13T Pro / Redmi K60 Ultra |
| Codename | `corot` |
| SoC | MediaTek MT6985 |
| Display | 1220×2712, 446 DPI |
| Touch | Goodix path |
| Power | BQ28Z610 / MT6375 |
| Wi-Fi | MT6639 path |
| Root volume test configuration | `userdata` |
| Main repository | `YukinoXNU` |
| Status | <span class="yx-status wip">In progress</span> |

::: info Device scope
This page records the corot device configuration in the repository. The site does not claim that corot's user space or peripherals have been verified on real hardware; specific conclusions are subject to the repository logs and build records.
:::

## Repository contents

`devices/mediatek/xiaomi-corot/` contains:

- Early memory map and framebuffer.
- Input, Goodix touch and button paths.
- BQ28Z610 / MT6375 power paths.
- MT6639 Wi-Fi device paths.
- XNU native device source files and the native touch patch.
- `device.mk` product configuration.

The main `YukinoXNU` repository also contains the LK2nd menu, the Miuix selector and the shared XNU build system.

## Build

From the root of the `YukinoXNU` repository:

```sh
./build.sh --list
./build.sh xiaomi-corot debug
```

XNU build:

```sh
python3 build/xnu-linux.py kernel \
  --device-config devices/mediatek/xiaomi-corot/device.mk \
  --out out/xiaomi-corot/xnu/linux \
  --jobs 8
```

For dependencies, boot v4 packaging and flashing steps, see [Build](/en/guide/building), [Boot](/en/guide/booting) and [Flashing](/en/guide/flashing).

## Current boundaries

- The presence of device configuration and driver source does not mean user space is stable.
- The final status of display, touch, power and Wi-Fi is determined by the device logs.
- Do not copy registers, panels or calibration data from Pearl or other devices.
- The site does not claim that corot GPU, Wi-Fi or SpringBoard is complete.

## Related pages

- [Device list](/en/devices/)
- [Boot chain](/en/architecture/boot-chain)
- [XNU](/en/architecture/xnu)
- [Build](/en/guide/building)
