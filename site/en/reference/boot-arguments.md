---
title: Boot arguments
description: Common boot arguments parsed by XNU and the current device layer.
---

# Boot arguments

Boot arguments are written into the payload through `--command-line` in `pack-xnu.py`:

```sh
python3 build/pack-xnu.py \
  --kernel out/<product>/xnu/linux/kernel \
  --command-line "-v serial=1" \
  --output out/<codename>/payload/xnu-payload.bin
```

Arguments are parsed by XNU and each device layer's source. This page lists only common entries; whether an argument takes effect depends on the current source.

::: info Device scope
The argument tables below mainly come from Pearl / MT6895's current device layer. Available arguments for corot, cannon, and zircon depend on their respective `device.mk` and source; do not copy debug combinations across devices.
:::

## Boot and logging

| Argument | Purpose |
| --- | --- |
| `-v` | Verbose kernel log |
| `serial=1` | Select the serial console |
| `-s` | Single-user or debug boot |
| `-x` | Safe mode |
| `pearllog` | Pearl logging switch |
| `pearllog_dump` | Dump Pearl logs |
| `yukino-crash-log` | Crash log path or switch |
| `wdt` | Watchdog settings |
| `maxmem` | Limit usable memory |

## Storage and root volume

| Argument | Purpose |
| --- | --- |
| `rootdev` | Root device |
| `ufsroot` | UFS root partition |
| `ufsrw=1` | Writable root volume |
| `ufswait` | UFS wait policy |
| `ufscache` | Cache policy |
| `yukino-root-rw=1` | Root volume read/write |
| `yukino-unsealed-root=1` | Unsealed root volume |
| `apfs_*` | APFS experimental arguments; read the source before use |

## Display

| Argument | Purpose |
| --- | --- |
| `disp-probe=1` | Display probe |
| `pearlfb_probe_surfaces=1` | Surface path logging |
| `pearlfb_trace=1` | Framebuffer tracing |
| `pearlfb_native=1` | Native framebuffer path |
| `pearlfb_fallback=1` | Fallback path |
| `pearlfb_hz` / `panel-hz` | Refresh rate selection |
| `fb-vblank` | vblank behavior |
| `pearlfb_console_off=1` | Disable the framebuffer console |
| `pearlfb_noconsole=1` | Do not use the framebuffer console |

## GPU and Metal

| Argument | Purpose |
| --- | --- |
| `yukino-gpu-probe=1` | GPU probe |
| `yukino-metal-replace=1` | Metal frontend replacement experiment |
| `mali-test=1` | GPU test path |
| `mali-sample=1` | Sampling or readback test |
| `mali-sync=1` | Sync path |
| `mali-contig` | Contiguous memory policy |
| `mali-pool` | Memory pool |
| `mali-libs` | Userland library path |
| `mali-blocks` | Block layout |
| `mali-bo-trace` | Buffer object tracing |

There are many GPU arguments. See the parsing code in `application/gpu/` for the complete list.

## Wi-Fi

| Argument | Purpose |
| --- | --- |
| `yukino-wifi-probe=1` | Read-only SOC7 probe |
| `yukino-wifi-off=1` | Disable the Wi-Fi path |
| `yukino-wifi-frontend-test=1` | Frontend test |

## Touch

| Argument | Purpose |
| --- | --- |
| `yukino-touch-debug=1` | Touch debug logging |
| `nvt-force-poll=1` | Force polling |
| `nvt-fw` / `nvt-fw-update` | Firmware selection or update |
| `nvt-reset=1` | Reset the controller |
| `nvt-10s=1` | Boot delay |
| `nvt-hw-spi` | Bus selection |
| `nvt-display-reinit=1` | Display reinitialization |
| `nvt-start-delay-ms` | Boot delay in milliseconds |

## USB and SCP

| Argument | Purpose |
| --- | --- |
| `yukino-usb=...` | USB control path |
| `usb-mmio-posted=...` | MMIO posted behavior |
| `disable-uart-irq=...` | Serial IRQ debugging |
| `scp-step=N` | SCP boot stage |

## Usage principles

- Start from a minimal argument set and add one group at a time.
- Record the complete command line, image hashes, and logs.
- Do not copy argument combinations from other devices or older sessions.
- Use arguments with side effects only for local experiments; do not write them into defaults.

## Related pages

- [Booting](/en/guide/booting)
- [Debugging](/en/guide/debugging)
- [Commands](/en/reference/commands)
