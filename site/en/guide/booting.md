---
title: Booting
description: Boot flow and expected results from boot v4 through LK2nd, XNU, and SpringBoard.
---

# Booting

<div class="yx-device-head">
  <span class="yx-status verified">Pearl Verified</span>
  <span class="yx-meta">See device pages for other device stages</span>
</div>

## Boot sequence

```text
Android boot v4
  -> LK2nd
  -> LK2nd menu
  -> XNU payload
  -> launchd
  -> SpringBoard
```

LK2nd handles early display, touch, keys, the menu, and handoff. Pearl currently loads userland from `iosroot`, and launchd starts SpringBoard. Other devices may still be at an earlier LK2nd or XNU stage.

See [Boot chain](/en/architecture/boot-chain) for a more complete layered explanation.

## LK2nd menu

Current menu behavior is based on on-device testing. Pearl's state is:

- Android is selected by default, with a 10-second countdown.
- Selecting iOS manually starts XNU.
- Advanced options depend on the current LK2nd implementation.
- If no selection is made, the countdown selects the default item.

See [LK2nd](/en/architecture/lk2nd) for the menu and key paths.

## Preparing the payload

```sh
python3 build/pack-xnu.py \
  --kernel out/<product>/xnu/linux/kernel \
  --command-line "-v serial=1" \
  --output out/<codename>/payload/xnu-payload.bin
```

Do not copy the arguments verbatim. First confirm boot with a minimal set, then add debug options per [Boot arguments](/en/reference/boot-arguments).

## Packaging boot v4

```sh
./build.sh <product> debug \
  --xnu-bootstrap \
  --xnu-bundle out/<codename>/payload/xnu-payload.bin \
  --target boot-v4 \
  --boot-header out/<codename>/inputs/boot_a.img \
  --vendor-boot out/<codename>/inputs/stock-vendor_boot.img \
  --fdt out/<codename>/inputs/live.dtb
```

Confirm the output image and report:

```sh
find out -name lk-boot-v4.img -maxdepth 4
find out -name lk-boot-v4.json -maxdepth 4
```

The actual build output is authoritative for paths.

## Flashing and booting

See [Flashing](/en/guide/flashing) for the full flashing procedure. Minimum checks:

```sh
fastboot devices
fastboot getvar current-slot
fastboot getvar partition-size:boot_a
```

Write to the partition for the current slot, then reboot. The fastboot path tested on Pearl does not support temporary booting; you must write to the boot partition and reboot. Other devices follow their own fastboot behavior.

## Expected results

When Pearl boots successfully:

- The LK2nd menu appears, and touch and keys work.
- After selecting iOS, XNU starts.
- XNU mounts the root volume and starts launchd.
- SpringBoard appears.

When problems occur:

- LK2nd stage: read the serial log or the LK2nd RAM log.
- XNU stage: read pstore / ramoops or the XNU console ring at the end of `iosroot`.
- Userland stage: use the CDC console to read status and take screenshots.

See [Debugging](/en/guide/debugging) for specific commands.

::: warning Do not use this to judge stability
Reaching SpringBoard does not mean the GPU, Wi-Fi, wallpaper, or system compositing is stable. Other devices do not automatically inherit Pearl's results. Device pages mark status based only on evidence.
:::

## Related pages

- [Building](/en/guide/building)
- [Flashing](/en/guide/flashing)
- [XNU](/en/architecture/xnu)
- [Output layout](/en/reference/output-layout)
