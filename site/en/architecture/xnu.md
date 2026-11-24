---
title: XNU
description: Native XNU builds, device layer and user space boot on MediaTek devices.
---

# XNU

<div class="yx-device-head">
  <span class="yx-status verified">Verified</span>
  <span class="yx-meta">MediaTek · iOS 16.7.16 · current Pearl configuration</span>
</div>

Yukino-XNU uses native XNU sources and a local patch series to build an ARM64 kernel on a Linux host. The goal is not to emulate iOS, but to run XNU directly on MediaTek devices.

## Device configurations

Hardware device configurations currently in the repository:

| Device | Config path | Current stage |
| --- | --- | --- |
| corot | `devices/mediatek/xiaomi-corot/device.mk` | In progress |
| Pearl | `devices/mediatek/xiaomi-pearl/device.mk` | Most complete verified sample so far |
| cannon | `devices/mediatek/xiaomi-cannon/device.mk` | Early CPU/GIC/console |
| zircon | `devices/xiaomi/zircon/device.mk` | Build-time configuration, not implemented |

### Pearl configuration

Key entries in `devices/mediatek/xiaomi-pearl/device.mk`:

| Item | Value |
| --- | --- |
| SoC | `MT6895` |
| Product | `xiaomi-pearl` / `pearl` |
| CPU | 8 PEs, 4× Cortex-A78 + 4× Cortex-A55 |
| Machine configuration | `VMAPPLE` + Pearl board configuration |
| Device class | `d22ap` / `iPhone15,3` |
| OS profile | `ios-16.7.16-20H392` |
| Root partition | `iosroot` |

## Build

```sh
python3 build/xnu-linux.py kernel \
  --device-config <device-config> \
  --out out/<product>/xnu/linux \
  --jobs 8
```

The builder will:

- Prepare a pinned XNU source version.
- Apply the ordered patch series.
- Select device layer source files according to `device.mk`.
- Generate the kernel, ADT, build metadata and inputs required for prelink.

Output paths and hashes are defined by `build.json` and the build log.

## Device layer

Pearl's device layer covers the most complete implementation sample to date:

| Area | Main source files |
| --- | --- |
| Display | `xnu_display.c`, `application/display/` |
| Touch | `xnu_touch.c`, `application/touch/` |
| Buttons | `xnu_buttons.c` |
| USB CDC | `xnu_cdc_control.c`, `application/include/lk/pearl_cdc_control.h` |
| Storage | `kernel_storage.c`, UFS overlay |
| GPU | `xnu_gpu.c`, `xnu_gpueb.c`, `xnu_csf.c`, `application/gpu/` |
| Wi-Fi | `xnu_wifi*.c`, `application/wifi/` |
| Power | `xnu_power.c`, `application/power/` |
| Audio | `xnu_audio.c`, `application/audio/` |
| SCP / sensors | `xnu_scp.c`, `scp_protocol.c`, `sensor_values.c` |

These files indicate the current implementation path only; they do not mean every subsystem is already stable. corot, cannon and zircon use the device source files in their own directories and cannot directly reuse Pearl's hardware values.

## User space

Pearl's current path is XNU reading the system volume from `iosroot`, starting launchd, and launchd then starting SpringBoard, backboardd, mediaserverd and other processes. See each device page for the user space stage of other devices.

User space issues need to be distinguished:

- The kernel did not boot to launchd.
- launchd started but SpringBoard did not appear.
- SpringBoard appeared but display, GPU, Wi-Fi or wallpaper are abnormal.

Each layer has a different log channel; see [Debugging](/en/guide/debugging).

## Current boundaries

- System composition, GPU filters and frame submission are still in progress.
- Wallpaper and PosterBoard are not complete.
- Wi-Fi is not claimed to be usable for networking.
- This is not "full iOS", nor a daily usable system.
- The site does not automatically apply Pearl's verification results to corot, cannon or zircon.
- Apple firmware, IPSWs or user space images are not published.

## Related pages

- [Boot chain](/en/architecture/boot-chain)
- [Memory](/en/architecture/memory)
- [Boot arguments](/en/reference/boot-arguments)
