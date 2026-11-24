---
title: Flashing
description: Fastboot checks, boot partition writes, and the recovery procedure for Yukino-XNU.
---

# Flashing

<div class="yx-device-head">
  <span class="yx-status verified">Verified</span>
  <span class="yx-meta">fastboot · boot_a / boot_b · 64 MiB</span>
</div>

::: danger Confirm the device and partition first
The wrong partition, image, or slot can make the device unbootable. Before flashing, confirm the device codename, current slot, and boot partition size. Do not write to modem, persist, nvdata, or any Apple partition.
:::

## Entering fastboot

```sh
adb reboot bootloader
fastboot devices
```

If `fastboot devices` does not show the device, first check the USB cable, permissions, and udev rules.

## Checking the partition

```sh
fastboot getvar current-slot
fastboot getvar partition-size:boot_a
fastboot getvar partition-size:boot_b
```

The boot partition size measured on Pearl is 64 MiB. For other devices, read the actual limit with `fastboot getvar partition-size`. The image must be smaller than the partition size.

## Writing to the current slot

Assume the current slot is `a`:

```sh
fastboot flash boot_a <lk-boot-v4.img>
fastboot reboot
```

If the current slot is `b`, write to `boot_b`. Do not switch slots arbitrarily just to flash boot.

::: warning Temporary boot is not supported
The fastboot path tested on Pearl does not support temporary booting with `fastboot boot <image>`. You must write the image to the current boot partition and reboot to verify. Other devices follow their own fastboot behavior.
:::

## Restoring Android

Prepare a bootable Android boot image and write it to the same slot:

```sh
fastboot flash boot_a <stock-or-android-boot>.img
fastboot reboot
```

Restore images are for local testing only. Do not commit vendor images to the repository or site.

## Verification

- The device reaches the LK2nd menu.
- Selecting Android returns to Android.
- Selecting iOS enters XNU.
- On failure, read logs per [Debugging](/en/guide/debugging).

## Related pages

- [Building](/en/guide/building)
- [Booting](/en/guide/booting)
- [Debugging](/en/guide/debugging)
