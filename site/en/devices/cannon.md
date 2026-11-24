---
title: Redmi Note 9
description: Cannon MT6853 early bring-up, display, touch and current boundaries.
---

# Redmi Note 9

<div class="yx-device-head">
  <span class="yx-status wip">In progress</span>
  <span class="yx-meta">MT6853 · 1080×2340</span>
</div>

| Item | Value |
| --- | --- |
| Device | Redmi Note 9 |
| Model | M2007J22C |
| Codename | `cannon` |
| SoC | MediaTek MT6853 |
| Display | 1080×2340, 384 DPI |
| Touch | Novatek path |
| Boot format | Android header v2 |
| Status | <span class="yx-status wip">In progress</span> |

::: warning Current stage
Cannon is an early bring-up configuration. The repository explicitly records that only a native CPU/GIC/console profile exists, with no root storage and no iOS user space.
:::

## Current contents

`devices/mediatek/xiaomi-cannon/` contains:

- Early memory map and framebuffer.
- CPU/GIC/console initial configuration.
- Novatek touch initialization path.
- Novatek firmware and key-related source files.
- `device.mk` product configuration.

Currently absent:

- A usable root volume and persistent storage.
- iOS user space or SpringBoard.
- Any site declaration that GPU, Wi-Fi or audio is complete.

## Build

From the root of the `YukinoXNU-Cannon` repository:

```sh
./build.sh --list
./build.sh xiaomi-cannon debug
```

The Cannon repository also keeps the corot configuration for reference, but do not treat corot hardware parameters as facts about Cannon.

## Current boundaries

- Describe the current stage only according to the CPU/GIC/console profile in the repository.
- The presence of touch firmware and the Novatek path does not mean whole-device input is verified.
- Do not publish firmware, calibration data, serial numbers or MAC addresses.
- For user space, GPU, Wi-Fi and storage status, see later device logs.

## Related pages

- [Device list](/en/devices/)
- [Build](/en/guide/building)
- [Debugging](/en/guide/debugging)
