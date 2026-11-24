---
title: QEMU virt
description: Yukino-XNU development and boot chain validation environment on QEMU virt.
---

# QEMU virt

<div class="yx-device-head">
  <span class="yx-status host">Host verified</span>
  <span class="yx-meta">qemu-virt · host-only</span>
</div>

QEMU virt is used to validate the generic paths for LK2nd entry, exceptions, framebuffer and XNU handoff. It does not represent Pearl hardware capabilities, and cannot be used to prove that iOS user space, GPU, Wi-Fi or power management works on real hardware.

## Uses

- Quickly regress LK2nd entry and exception paths on the host.
- Validate synthetic fixtures for simplefb, console and XNU handoff.
- Check build and boot scripts without touching real hardware.

## Build

```sh
./build.sh --list
./build.sh qemu-virt release
```

Basic smoke test:

```sh
python3 build/smoke.py out/qemu-virt/gnu/lk.bin
```

Adjust the image path to match the build output. Optional fixtures:

```sh
python3 build/smoke.py out/qemu-virt/gnu/lk.bin --debug --exception --smp
python3 build/smoke.py out/qemu-virt/gnu/lk.bin --framebuffer
```

## Boundaries

- Does not include Pearl UFS, touch, GPU, Wi-Fi, power or USB implementations.
- Does not boot real iOS user space.
- QEMU results should not be treated as device verification.

## Related pages

- [Build](/en/guide/building)
- [LK2nd](/en/architecture/lk2nd)
- [Boot chain](/en/architecture/boot-chain)
