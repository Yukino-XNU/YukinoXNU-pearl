---
title: Commands
description: Common build, packaging, flashing, log, and site commands for Yukino-XNU.
---

# Commands

Unless stated otherwise, all commands run from the repository root. The current build output is authoritative for paths.

## Build

| Command | Purpose |
| --- | --- |
| `./build.sh --list` | List products |
| `./build.sh <product> debug --check-deps` | Check dependencies |
| `./build.sh <product> debug --deps-only` | Install dependencies only |
| `./build.sh <product> debug` | Build LK2nd |
| `./build.sh qemu-virt release` | Build the QEMU variant |

Use the product names reported by `./build.sh --list`, for example `xiaomi-corot`, `xiaomi-pearl`, `xiaomi-cannon`, and `zircon`.

## XNU

```sh
python3 build/xnu-linux.py kernel \
  --device-config <device-config> \
  --out out/<product>/xnu/linux \
  --jobs 8
```

```sh
python3 build/pack-xnu.py \
  --kernel out/<product>/xnu/linux/kernel \
  --command-line "-v serial=1" \
  --output out/<codename>/payload/xnu-payload.bin
```

## boot v4

```sh
./build.sh <product> debug \
  --xnu-bootstrap \
  --xnu-bundle out/<codename>/payload/xnu-payload.bin \
  --target boot-v4 \
  --boot-header out/<codename>/inputs/boot_a.img \
  --vendor-boot out/<codename>/inputs/stock-vendor_boot.img \
  --fdt out/<codename>/inputs/live.dtb
```

## fastboot

| Command | Purpose |
| --- | --- |
| `adb reboot bootloader` | Enter fastboot |
| `fastboot devices` | Check the device |
| `fastboot getvar current-slot` | Current slot |
| `fastboot getvar partition-size:boot_a` | Boot partition size |
| `fastboot flash boot_a <image>` | Write to the current slot |
| `fastboot reboot` | Reboot |

## CDC (Pearl)

CDC tools and product names may differ on other devices. The commands below are the Pearl device repository tools.

| Command | Purpose |
| --- | --- |
| `python3 build/pearl-cdc-control.py hello` | Handshake |
| `python3 build/pearl-cdc-control.py status` | Status |
| `python3 build/pearl-cdc-control.py bootargs` | Boot arguments |
| `python3 build/pearl-cdc-control.py diag` | Diagnostics |
| `python3 build/pearl-cdc-control.py screenshot --output <png>` | Screenshot |
| `python3 build/pearl-cdc-control.py readfile <path> <offset> <length>` | Read file |

## Logs

| Command | Purpose |
| --- | --- |
| `python3 tools/xnu-log-fetch.py --output <log>` | Read the XNU console ring |
| `python3 build/read-log.py <snapshot>` | Decode the LK2nd RAM log |
| `python3 build/pearl-cdc-control.py diag` | Current device diagnostics |

## Tests

```sh
python3 build/smoke.py out/qemu-virt/gnu/lk.bin
python3 build/smoke.py out/qemu-virt/gnu/lk.bin --exception
python3 build/smoke.py out/qemu-virt/gnu/lk.bin --framebuffer
```

## Documentation site

```sh
cd site
npm install
npm run check
npm run build
npm run dev
```

## Related pages

- [Building](/en/guide/building)
- [Flashing](/en/guide/flashing)
- [Debugging](/en/guide/debugging)
- [Output layout](/en/reference/output-layout)
