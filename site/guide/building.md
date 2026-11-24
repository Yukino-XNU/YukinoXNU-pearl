---
title: 构建
description: Yukino-XNU 的宿主依赖、多设备 LK2nd 构建、XNU 构建和 boot v4 打包入口。
---

# 构建

<div class="yx-device-head">
  <span class="yx-status host">宿主验证</span>
  <span class="yx-meta">Linux host · Python 3 · make</span>
</div>

Yukino-XNU 的核心构建不依赖 site 或 Node。Node 只用于构建这个文档站。每个设备仓库都有自己的 `device.mk` 和产品名，先确认当前仓库。

## 依赖

需要：

- Linux 宿主机。
- Python 3。
- `make` 和可用的 C 交叉工具链。
- 足够的磁盘空间。工具链和构建产物可能较大。

先检查依赖：

```sh
./build.sh <product> debug --check-deps
```

只安装依赖、不构建：

```sh
./build.sh <product> debug --deps-only
```

构建器会把固定工具链放到 `build/tools/`，该目录不提交。

## 选择产品

```sh
./build.sh --list
```

产品名以各仓库的实际列表为准：

| 仓库 | 产品 | 设备 |
| --- | --- | --- |
| `YukinoXNU` | `xiaomi-corot` | corot |
| `YukinoXNU-pearl` | `xiaomi-pearl` | Pearl |
| `YukinoXNU-Cannon` | `xiaomi-cannon` | cannon |
| `YukinoXNU-Zircon` | `zircon` | zircon |
| 各仓库 | `qemu-virt` | QEMU 验证环境 |

示例：

```sh
./build.sh xiaomi-corot debug
./build.sh xiaomi-pearl debug
./build.sh xiaomi-cannon debug
./build.sh zircon release
```

默认 target 是 `all`，即 LK2nd。更多 target 由 `build.py --help` 和 Makefile 决定。

## LK2nd

```sh
./build.sh <product> debug
```

输出在 `out/` 下。实际路径、镜像大小和哈希以构建日志为准。不要把 `out/` 提交到仓库。

## XNU

XNU 单独构建：

```sh
python3 build/xnu-linux.py kernel \
  --device-config <device-config> \
  --out out/<product>/xnu/linux \
  --jobs 8
```

设备配置路径：

| 设备 | 配置 |
| --- | --- |
| corot | `devices/mediatek/xiaomi-corot/device.mk` |
| Pearl | `devices/mediatek/xiaomi-pearl/device.mk` |
| cannon | `devices/mediatek/xiaomi-cannon/device.mk` |
| zircon | `devices/xiaomi/zircon/device.mk` |

检查 `build.json` 和内核 Mach-O 是否存在：

```sh
ls -lh out/<product>/xnu/linux/kernel
python3 -m json.tool out/<product>/xnu/linux/build.json | head
```

## 打 XNU payload

```sh
python3 build/pack-xnu.py \
  --kernel out/<product>/xnu/linux/kernel \
  --command-line "-v serial=1" \
  --output out/<codename>/payload/xnu-payload.bin
```

命令参数会影响启动行为。参数说明见 [启动参数](/reference/boot-arguments)。不要复制未验证的参数组合。

## boot v4

boot v4 打包需要从设备侧取得的原始 `boot` header 和 `vendor_boot`。这些文件不随仓库发布。

```sh
./build.sh <product> debug \
  --xnu-bootstrap \
  --xnu-bundle out/<codename>/payload/xnu-payload.bin \
  --target boot-v4 \
  --boot-header out/<codename>/inputs/boot_a.img \
  --vendor-boot out/<codename>/inputs/stock-vendor_boot.img \
  --fdt out/<codename>/inputs/live.dtb
```

输出通常为 `out/.../lk-boot-v4.img` 和对应的 JSON 报告。以构建日志为准。

::: warning 输入文件
`boot_a.img`、`stock-vendor_boot.img` 和 live FDT 只用于本地打包。不要提交到 Git，也不要上传到站点。
:::

## 文档站

```sh
cd site
npm install
npm run check
npm run build
```

构建产物在 `site/.vitepress/dist`。部署方式见 [site/README.md](https://github.com/Yukino-XNU/YukinoXNU/blob/main/site/README.md)。

## 下一步

- [设备移植流程](/guide/porting-flow)
- [启动](/guide/booting)
- [刷机](/guide/flashing)
- [调试](/guide/debugging)
- [输出布局](/reference/output-layout)
