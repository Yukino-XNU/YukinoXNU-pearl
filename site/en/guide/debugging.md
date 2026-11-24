---
title: Debugging
description: LK2nd serial, XNU console ring, CDC console, and screenshot tools.
---

# Debugging

<div class="yx-device-head">
  <span class="yx-status verified">Verified</span>
  <span class="yx-meta">CDC · pstore · ramoops · serial</span>
</div>


::: info Device scope
The commands on this page use the Redmi Note 12T Pro (Pearl) as an example.
:::

Determine the failure stage first, then choose a log channel. Do not keep swapping images without reading logs.

## CDC console

After XNU userland starts, Pearl exposes a CDC device:

```text
/dev/serial/by-id/usb-MediaTek_Pearl_XNU_Serial_0001-if00
```

Common controls:

```sh
python3 build/pearl-cdc-control.py hello
python3 build/pearl-cdc-control.py status
python3 build/pearl-cdc-control.py bootargs
python3 build/pearl-cdc-control.py version
python3 build/pearl-cdc-control.py uptime
python3 build/pearl-cdc-control.py diag
```

Screenshot:

```sh
python3 build/pearl-cdc-control.py screenshot --output out/pearl/cdc-screen.png
```

File reads:

```sh
python3 build/pearl-cdc-control.py stat /private/var/tmp/example.log
python3 build/pearl-cdc-control.py readfile /private/var/tmp/example.log 0 256
```

The tool only works on an already-open CDC device and does not retry operations with side effects. See `--help` for exact arguments.

::: warning Serial output and screenshots may contain private data
Logs, screenshots, and file contents may contain device identifiers or user data. Remove serial numbers, MAC addresses, accounts, and unique device identifiers before publishing.
:::

## XNU console ring

The XNU console maintains a 200 MiB circular text region at the end of `iosroot`. You can read it from Android (`adb root`) or TWRP:

```sh
python3 tools/xnu-log-fetch.py --output out/pearl/xnu-console.log
```

Arguments:

```sh
python3 tools/xnu-log-fetch.py \
  --serial <fastboot-serial> \
  --partition iosroot \
  --output out/pearl/xnu-console.log
```

Only extract the byte range corresponding to the current boot; do not copy the whole partition.

## LK2nd logs

At the LK2nd stage you can:

- Read serial output directly.
- Read pstore / ramoops records.
- Run the following on a stopped LK2nd RAM snapshot:

```sh
python3 build/read-log.py <snapshot> --json
```

Confirm the snapshot contains valid `YXLKLOG1` records.

## pstore / ramoops

Pearl's pstore records are provided by the device tree and kernel arguments. When reading them:

- Select the record corresponding to the current boot.
- Do not publish an entire pstore segment directly.
- Crash logs may contain memory addresses and user data.

## Common check order

1. Whether fastboot detects the device.
2. Whether the boot image size exceeds the partition limit.
3. Whether the LK2nd menu appears.
4. Whether LK2nd triggers an exception or watchdog.
5. Whether the XNU payload is loaded.
6. Whether XNU reaches launchd.
7. Whether CDC is available.

## Related pages

- [Booting](/en/guide/booting)
- [Flashing](/en/guide/flashing)
- [Commands](/en/reference/commands)
- [Output layout](/en/reference/output-layout)
