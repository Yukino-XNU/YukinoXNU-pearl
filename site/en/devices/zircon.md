---
title: Redmi Note 13 Pro+
description: Zircon MT6886 compile-time configuration and current not-implemented boundaries.
---

# Redmi Note 13 Pro+

<div class="yx-device-head">
  <span class="yx-status todo">Not implemented</span>
  <span class="yx-meta">MT6886 · compile-only</span>
</div>

| Item | Value |
| --- | --- |
| Device | Redmi Note 13 Pro+ |
| Codename | `zircon` |
| SoC | MediaTek MT6886 / Dimensity 7200-Ultra |
| Configuration | `devices/xiaomi/zircon/device.mk` |
| Repository | `YukinoXNU-Zircon` |
| Status | <span class="yx-status todo">Not implemented</span> |

::: danger Do not treat it as a supported device
The Zircon repository currently contains only a compile-time product configuration and a platform skeleton. There is no implemented MT6886 hardware support, and no conclusions about device boot or iOS user space.
:::

## Current contents

Zircon documentation in the repository records:

- Product discovery and configuration parsing are integrated into the build system.
- The MT6886 platform has only a compile-time skeleton.
- The XNU source baseline is pinned.
- The corot configuration is kept as a reference, but MT6985 registers or memory layouts cannot be copied.

Repository documentation entry points:

```text
docs/architecture/ROADMAP.md
docs/architecture/MT6886-PORTING-MAP.md
docs/hardware/MT6886.md
docs/progress/STATUS.md
```

## Build

From the root of the `YukinoXNU-Zircon` repository:

```sh
./build.sh --list
./build.sh zircon release --dry-run
```

A host build can run once the toolchain is prepared, but that is only a host build result; it does not mean the device can boot.

## Current boundaries

- No boot chain verification on real hardware.
- No LK2nd to XNU handoff.
- No iOS or macOS user space.
- No runtime hardware values for MT6886.
- Do not treat corot / MT6985 configuration as Zircon defaults.

## Related pages

- [Device list](/en/devices/)
- [Build](/en/guide/building)
- [Boot chain](/en/architecture/boot-chain)
- [XNU](/en/architecture/xnu)
