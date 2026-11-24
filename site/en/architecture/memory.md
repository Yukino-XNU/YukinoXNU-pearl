---
title: Memory
description: Memory handoff from LK2nd to XNU, framebuffer, pstore and device reserved regions.
---

# Memory

<div class="yx-device-head">
  <span class="yx-status host">Host verified</span>
  <span class="yx-meta">FDT · carveout · framebuffer · pstore</span>
</div>

The memory layout is defined by the device live DT, `memory_map.c` and the XNU boot log. This page records stable principles and does not treat the addresses of any one version as a permanent ABI.

## Handoff principles

Before jumping to XNU, LK2nd must:

- Establish an identity mapping and mark the attributes of MMIO, DRAM and the framebuffer.
- Map the framebuffer as Normal Non-cacheable to avoid byte-wise Device accesses.
- Collect the reserved regions for UFS, Wi-Fi, GPU, SCP and pstore.
- Publish nodes consumable by XNU in the FDT / ADT.
- Disable the MMU and caches to meet the XNU entry requirements.

After XNU boots, it no longer assumes these regions can be reused. Large temporary mappings should be established and released on demand.

## Reserved regions

| Region | Purpose | Notes |
| --- | --- | --- |
| Framebuffer | LK2nd console and XNU simplefb | 1080×2460, stride depends on the actual panel |
| pstore / ramoops | Crashes and logs | `device.mk` records the console start as `0x48120000` |
| UFS | Root volume and user data | Partitions such as `iosroot` and `userdata` are selected by the UFS overlay |
| GPU | GPUEB / Mali | Established by GPUEB and the GPU driver |
| Wi-Fi | SOC7 / WFDMA / EMI | Established by the Wi-Fi runtime and the N9 firmware flow |
| SCP | RV55 / sensorhub | Source DT ranges such as `mediatek,SCP-reserved` |

`device.mk` also states:

- 64-byte cache line.
- Two CPU clusters.
- GIC PPI numbers follow MT6895.
- All 8 PEs must be reported to XNU.

These values come from the current board configuration; check them against the live DT and hardware documentation before changing them.

## User space memory

XNU maps device registers through interfaces such as `ml_io_map` and `ml_io_map_wcomb`. Large temporary DMA or sensor queues should not occupy permanent WCOMB mappings for long periods, or the fixed-size `io_submap` may be exhausted.

If allocation failures or panics occur:

1. Record the panic string and call stack.
2. Check whether large permanent mappings were established early in boot.
3. Compare with the XNU console ring at the end of `iosroot`.
4. Restore the previous boot before reproducing.

## Evidence

- live DT and the `/yukino-memory` node.
- LK2nd memory plan logs.
- XNU `build.json` and boot logs.
- panic / pstore records.

## Related pages

- [Boot chain](/en/architecture/boot-chain)
- [LK2nd](/en/architecture/lk2nd)
- [XNU](/en/architecture/xnu)
- [Output layout](/en/reference/output-layout)
