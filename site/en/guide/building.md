---
title: Building
description: Host dependencies, multi-device LK2nd builds, XNU builds, and the boot v4 packaging entry point for Yukino-XNU.
---

# Building

<div class="yx-device-head">
  <span class="yx-status host">Host verified</span>
  <span class="yx-meta">Linux host · Python 3 · make</span>
</div>

Yukino-XNU's core build does not depend on the site or Node. Node is only used to build this documentation site. Each device repository has its own `device.mk` and product name, so confirm the current repository first.

## Dependencies

Required:

- A Linux host.
- Python 3.
- `make` and a working C cross toolchain.
- Sufficient disk space. Toolchains and build artifacts can be large.

Check dependencies first:

```sh
./build.sh <product> debug --check-deps
```

Install dependencies only, without building:

```sh
./build.sh <product> debug --deps-only
```

The builder places the pinned toolchain under `build/tools/`; that directory is not committed.

## Selecting a product

```sh
./build.sh --list
```

Product names follow the actual list in each repository:

| Repository | Product | Device |
| --- | --- | --- |
| `YukinoXNU` | `xiaomi-corot` | corot |
| `YukinoXNU-pearl` | `xiaomi-pearl` | Pearl |
| `YukinoXNU-Cannon` | `xiaomi-cannon` | cannon |
| `YukinoXNU-Zircon` | `zircon` | zircon |
| Each repository | `qemu-virt` | QEMU validation environment |

Examples:

```sh
./build.sh xiaomi-corot debug
./build.sh xiaomi-pearl debug
./build.sh xiaomi-cannon debug
./build.sh zircon release
```

The default target is `all`, which is LK2nd. Additional targets are determined by `build.py --help` and the Makefile.

## LK2nd

```sh
./build.sh <product> debug
```

Output is under `out/`. The build log is authoritative for the actual paths, image sizes, and hashes. Do not commit `out/` to the repository.

## XNU

XNU is built separately:

```sh
python3 build/xnu-linux.py kernel \
  --device-config <device-config> \
  --out out/<product>/xnu/linux \
  --jobs 8
```

Device configuration paths:

| Device | Configuration |
| --- | --- |
| corot | `devices/mediatek/xiaomi-corot/device.mk` |
| Pearl | `devices/mediatek/xiaomi-pearl/device.mk` |
| cannon | `devices/mediatek/xiaomi-cannon/device.mk` |
| zircon | `devices/xiaomi/zircon/device.mk` |

Check that `build.json` and the kernel Mach-O exist:

```sh
ls -lh out/<product>/xnu/linux/kernel
python3 -m json.tool out/<product>/xnu/linux/build.json | head
```

## Packing the XNU payload

```sh
python3 build/pack-xnu.py \
  --kernel out/<product>/xnu/linux/kernel \
  --command-line "-v serial=1" \
  --output out/<codename>/payload/xnu-payload.bin
```

Command-line arguments affect boot behavior. See [Boot arguments](/en/reference/boot-arguments). Do not copy unverified argument combinations.

## boot v4

boot v4 packaging requires the original `boot` header and `vendor_boot` obtained from the device. These files are not distributed with the repository.

```sh
./build.sh <product> debug \
  --xnu-bootstrap \
  --xnu-bundle out/<codename>/payload/xnu-payload.bin \
  --target boot-v4 \
  --boot-header out/<codename>/inputs/boot_a.img \
  --vendor-boot out/<codename>/inputs/stock-vendor_boot.img \
  --fdt out/<codename>/inputs/live.dtb
```

The output is usually `out/.../lk-boot-v4.img` and a corresponding JSON report. Treat the build log as authoritative.

::: warning Input files
`boot_a.img`, `stock-vendor_boot.img`, and the live FDT are used only for local packaging. Do not commit them to Git or upload them to the site.
:::

## Documentation site

```sh
cd site
npm install
npm run check
npm run build
```

Build artifacts are in `site/.vitepress/dist`. See [site/README.md](https://github.com/Yukino-XNU/YukinoXNU/blob/main/site/README.md) for deployment.

## Next steps

- [Booting](/en/guide/booting)
- [Flashing](/en/guide/flashing)
- [Debugging](/en/guide/debugging)
- [Output layout](/en/reference/output-layout)
