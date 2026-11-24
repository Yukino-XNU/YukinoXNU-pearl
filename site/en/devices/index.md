---
title: Devices
description: MediaTek device list, current stages and status definitions for Yukino-XNU.
---

# Devices

Yukino-XNU currently maintains device configurations for 4 MediaTek hardware targets, plus one QEMU virt validation environment. Repositories are at different stages, and pages mark status according to actual configuration and reproducible evidence.

| Device | Status | Page |
| --- | --- | --- |
| Xiaomi 13T Pro / Redmi K60 Ultra | <span class="yx-status wip">In progress</span> | [View](/en/devices/corot) |
| Redmi Note 12T Pro | <span class="yx-status wip">In progress</span> | [View](/en/devices/pearl) |
| Redmi Note 9 | <span class="yx-status wip">In progress</span> | [View](/en/devices/cannon) |
| Redmi Note 13 Pro+ | <span class="yx-status todo">Not implemented</span> | [View](/en/devices/zircon) |
| QEMU virt | <span class="yx-status host">Host verified</span> | [View](/en/devices/qemu-virt) |

## Repositories and devices

| Repository | Device configuration | Notes |
| --- | --- | --- |
| `YukinoXNU` | `xiaomi-corot` | Main repository, corot and the shared build system |
| `YukinoXNU-pearl` | `xiaomi-pearl` | Pearl device repository |
| `YukinoXNU-Cannon` | `xiaomi-cannon` | Early Cannon bring-up, keeps corot as a reference |
| `YukinoXNU-Zircon` | `zircon` | MT6886 compile-time configuration, no hardware support yet |
| `YukinoXNU-Cezanne` | `xiaomi-corot` | Experimental corot repository, not counted as a separate device |
| `YukinoXNU-Rothko` | none | Empty repository, no device configuration |

`Rothko` currently has no `device.mk`, so it is not listed as a device. `Cezanne` reuses the corot configuration, so it is also not counted as a separate device.

## Status definitions

| Status | Meaning |
| --- | --- |
| <span class="yx-status verified">Verified</span> | Backed by device commands, serial logs, screenshots or build hashes |
| <span class="yx-status host">Host verified</span> | Verified only on the host or in QEMU, not yet reproduced on the target device |
| <span class="yx-status wip">In progress</span> | Code and experimental paths exist, conclusions are not yet stable |
| <span class="yx-status todo">Not implemented</span> | No working implementation at present |
| <span class="yx-status na">Not applicable</span> | The device lacks that hardware, or it is out of scope |

## Page scope

- Device pages describe only that device's configuration, current implementation and explicit boundaries.
- Do not copy device-specific parameters to another SoC. MT6985, MT6895, MT6853 and MT6886 cannot share register or memory layouts.
- For unverified features, write "In progress" or "Not implemented", not "basically usable".

## Adding a device page

Yukino-XNU does not use a device record generator. To add a device:

1. Confirm the device's `device.mk` exists in the repository.
2. Create a handwritten Markdown page under `site/devices/`.
3. Add links in the table on this page and in the `/devices/` sidebar in `config.mts`.
4. Record only reproduced status, and state the evidence boundaries.
5. See the [device porting flow](/en/guide/porting-flow) for the full process.
6. Run `npm run check` and `npm run build`.
