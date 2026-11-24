---
title: 命令
description: Yukino-XNU 常用构建、打包、刷机、日志和站点命令。
---

# 命令

所有命令默认从仓库根目录执行，另有说明除外。路径以当前构建输出为准。

## 构建

| 命令 | 作用 |
| --- | --- |
| `./build.sh --list` | 列出产品 |
| `./build.sh <product> debug --check-deps` | 检查依赖 |
| `./build.sh <product> debug --deps-only` | 只安装依赖 |
| `./build.sh <product> debug` | 构建 LK2nd |
| `./build.sh qemu-virt release` | 构建 QEMU 变体 |

产品名以 `./build.sh --list` 为准，例如 `xiaomi-corot`、`xiaomi-pearl`、`xiaomi-cannon`、`zircon`。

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

| 命令 | 作用 |
| --- | --- |
| `adb reboot bootloader` | 进入 fastboot |
| `fastboot devices` | 检查设备 |
| `fastboot getvar current-slot` | 当前 slot |
| `fastboot getvar partition-size:boot_a` | boot 分区大小 |
| `fastboot flash boot_a <image>` | 写入当前 slot |
| `fastboot reboot` | 重启 |

## CDC（Pearl）

其他设备的 CDC 工具和产品名可能不同。以下命令是 Pearl 的设备仓库工具。

| 命令 | 作用 |
| --- | --- |
| `python3 build/pearl-cdc-control.py hello` | 握手 |
| `python3 build/pearl-cdc-control.py status` | 状态 |
| `python3 build/pearl-cdc-control.py bootargs` | 启动参数 |
| `python3 build/pearl-cdc-control.py diag` | 诊断 |
| `python3 build/pearl-cdc-control.py screenshot --output <png>` | 截图 |
| `python3 build/pearl-cdc-control.py readfile <path> <offset> <length>` | 读文件 |

## 日志

| 命令 | 作用 |
| --- | --- |
| `python3 tools/xnu-log-fetch.py --output <log>` | 读取 XNU 控制台环 |
| `python3 build/read-log.py <snapshot>` | 解码 LK2nd RAM 日志 |
| `python3 build/pearl-cdc-control.py diag` | 当前设备诊断 |

## 测试

```sh
python3 build/smoke.py out/qemu-virt/gnu/lk.bin
python3 build/smoke.py out/qemu-virt/gnu/lk.bin --exception
python3 build/smoke.py out/qemu-virt/gnu/lk.bin --framebuffer
```

## 文档站

```sh
cd site
npm install
npm run check
npm run build
npm run dev
```

## 相关页面

- [构建](/guide/building)
- [刷机](/guide/flashing)
- [调试](/guide/debugging)
- [输出布局](/reference/output-layout)
