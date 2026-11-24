---
title: Device porting flow
description: The Yukino-XNU device porting flow from hardware inputs and LK2nd boot to XNU handoff and release.
---

# Device porting flow

<div class="yx-device-head">
  <span class="yx-status host">Process reference</span>
  <span class="yx-meta">boot v4 · LK2nd · XNU · HFSX</span>
</div>

This flow follows the UniXNU porting order but is rewritten for the actual Yukino-XNU structure. Yukino-XNU does not use UEFI, OpenCore or a `porting.toml` generator. The boot entry is LK2nd inside an Android boot v4 image, and device pages are maintained as Markdown.

Every step must leave a reproducible artifact, a device observation and the next measurement. A status only moves forward when evidence supports it.

## Status flow

```text
Not implemented → In progress → Host verified → Verified
```

| Status | Meaning |
| --- | --- |
| Not implemented | Only a plan or placeholder exists, with no working implementation |
| In progress | Code paths exist, but device behavior is unstable or incomplete |
| Host verified | Passed on the host or in QEMU, not yet reproduced on the target device |
| Verified | Backed by device commands, logs, screenshots or build hashes |

## 1. Identify the target and repository

Confirm the repository and product configuration:

```sh
./build.sh --list
```

Check:

- `devices/<vendor>/<codename>/device.mk` exists.
- The SoC, product name and device name match the repository.
- The repository has LK2nd, XNU and reference implementations for other devices.
- The target has working fastboot and a recoverable stock boot image.

The current hardware targets are Xiaomi 13T Pro / Redmi K60 Ultra, Redmi Note 12T Pro, Redmi Note 9 and Redmi Note 13 Pro+. QEMU virt is for host validation only.

**Result:** A confirmed device, SoC, repository and product name. Do not treat another SoC's values as facts for this target.

## 2. Collect hardware inputs

Collect from the stock DTS, firmware sources, partition table and device observations:

- CPU topology, GIC and timers.
- DRAM, reserved regions, framebuffer and pstore.
- UFS, GPT, `iosroot` and `userdata`.
- Panel, DSI, backlight and touch.
- Wi-Fi / Bluetooth, USB, PMIC and sensors.
- Firmware versions, partition sizes and fastboot behavior.

Write missing inputs into the device page or an internal record and state the next measurement. Do not fill gaps with another device's registers, calibration data or partition layout.

**Result:** A sourced hardware inventory and a list of missing inputs.

## 3. Create the product configuration

Fill in `device.mk`:

```text
SOC_VENDOR / SOC
DEVICE_ALIASES / DEVICE_CODENAME
PLATFORM_CONFIG
DEVICE_DIAGNOSTICS
XNU_CPU_COUNT
DISPLAY_DPI
BOOT_PARTITION_SIZE
DEVICE_SOURCES
XNU_DEVICE_SOURCES
```

Start with only the sources required to boot LK2nd. Add XNU device sources by stage.

```sh
./build.sh <product> debug --check-deps
./build.sh --list
```

**Result:** The product appears in the list, dependency checks pass, and the build system resolves the configuration.

## 4. Bring up LK2nd

LK2nd handles early display, input, menu, logging and handoff. Complete:

- Memory map and framebuffer.
- Serial or pstore logging.
- Touch, buttons and the boot menu.
- Android chainload path.

See [Build](/en/guide/building), [Boot](/en/guide/booting) and [Flash](/en/guide/flashing). Boot v4 packaging requires the original header, `vendor_boot` and live FDT captured from the device.

Stage checks:

- The panel lights up and text or the menu is visible.
- Touch and buttons operate the menu.
- The Android option returns to stock Android.
- Failures produce LK2nd logs or pstore records.

**Result:** The LK2nd menu appears on the target device, with working display, input and logging.

## 5. Add the XNU handoff

Once LK2nd enters the iOS path, prepare:

- The XNU kernel and payload.
- `boot_args`, ADT, framebuffer and RAM disk information.
- CPU, MMU and cache state required by `lk_xnu_jump`.

Build XNU and pack the payload:

```sh
python3 build/xnu-linux.py kernel \
  --device-config <device-config> \
  --out out/<product>/xnu/linux \
  --jobs 8

python3 build/pack-xnu.py \
  --kernel out/<product>/xnu/linux/kernel \
  --command-line "-v serial=1" \
  --output out/<codename>/payload/xnu-payload.bin
```

Read [Boot chain](/en/architecture/boot-chain), [LK2nd](/en/architecture/lk2nd) and [XNU](/en/architecture/xnu) for handoff details.

Stage checks:

- The XNU entry point executes.
- Early trace identifies the failing stage.
- The kernel mounts the root volume and starts launchd.
- On failure, record the last completed stage instead of flashing blindly.

**Result:** XNU reaches launchd, or produces a clear failing stage and log.

## 6. Root volume and user space

Pearl currently uses UFS `iosroot` and an HFSX single root volume. Complete:

- Root volume preparation and mount.
- Persistent data path.
- launchd and SpringBoard.
- XNU console ring reads.

See [Debugging](/en/guide/debugging) for root tools and checks. Do not publish Apple firmware, IPSW, root images, keybags, serial numbers or calibration data in the site or repository.

**Result:** The root volume mounts, launchd starts, and persistence behavior is recorded.

## 7. Adapt peripherals in dependency order

After both LK2nd and XNU boot, bring up peripherals in this order:

1. Platform and memory.
2. Storage.
3. Display and backlight.
4. Input.
5. USB.
6. GPU / Metal.
7. Wi-Fi / Bluetooth.
8. Audio, power, SCP / sensors.

Each item needs configuration, device commands, logs and current boundaries. Mark unverified capabilities as "In progress" or "Not implemented", not "basically working". Record driver details in the device page and source, with no separate driver section.

**Result:** Every peripheral has a clear status and reproducible evidence.

## 8. Build, flash and verify

Generate boot v4, flash the current slot, and follow [Boot](/en/guide/booting):

```sh
fastboot devices
fastboot getvar current-slot
fastboot getvar partition-size:boot_a
fastboot flash boot_a <lk-boot-v4.img>
fastboot reboot
```

Keep these results separate:

- Host or QEMU results.
- Actual device boot logs.
- LK2nd menu and pstore.
- XNU console ring, CDC status and screenshots.

Read the log before replacing an image. Record the image hash, boot stage, last valid log line and next action.

**Result:** A boot record with image hash, device log, known issues and next action.

## 9. Record and publish

The device page is the public source of truth. Before publishing, update:

- Device name, hardware modules and current stage.
- Verified features, current issues and explicit boundaries.
- Build entry points and evidence locations.
- Chinese and English pages with matching content.

Run the site checks:

```sh
cd site
npm run check
npm run build
```

Checklist:

- [ ] `device.mk` and product name resolve
- [ ] The LK2nd menu appears on device
- [ ] XNU handoff and device logs are recorded
- [ ] Root volume and user-space status are explicit
- [ ] Peripheral status does not exceed evidence
- [ ] Chinese and English device pages match
- [ ] `npm run check` passes
- [ ] `npm run build` passes
- [ ] No Apple firmware or private device data is published

**Result:** The device page, source and logs verify each other, the site builds, and the status is ready to publish.

## Related pages

- [Devices](/en/devices/)
- [Build](/en/guide/building)
- [Boot](/en/guide/booting)
- [Flash](/en/guide/flashing)
- [Debugging](/en/guide/debugging)
- [Boot chain](/en/architecture/boot-chain)
- [LK2nd](/en/architecture/lk2nd)
- [XNU](/en/architecture/xnu)
- [Memory](/en/architecture/memory)
