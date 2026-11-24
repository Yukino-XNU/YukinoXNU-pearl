---
title: 设备移植流程
description: Yukino-XNU 从硬件输入、LK2nd 启动、XNU handoff 到设备发布的完整流程。
---

# 设备移植流程

<div class="yx-device-head">
  <span class="yx-status host">流程参考</span>
  <span class="yx-meta">boot v4 · LK2nd · XNU · HFSX</span>
</div>

下面的流程参考 UniXNU 的移植顺序，但按 Yukino-XNU 的实际结构改写。Yukino-XNU 不使用 UEFI、OpenCore 或 `porting.toml` 生成器，启动入口是 Android boot v4 中的 LK2nd，设备页由 Markdown 维护。

每一步都要留下可复现的产物、设备观测和下一项测量。状态只在有证据时升级。

## 状态流

```text
未实现 → 调试中 → 宿主验证 → 已验证
```

| 状态 | 含义 |
| --- | --- |
| 未实现 | 只有计划或占位配置，没有可用实现 |
| 调试中 | 代码路径存在，设备行为不稳定或未完成 |
| 宿主验证 | 主机或 QEMU 通过，尚未在目标设备复现 |
| 已验证 | 有设备命令、日志、截图或构建哈希作为证据 |

## 1. 确定目标与仓库

先确认设备对应的仓库和产品配置：

```sh
./build.sh --list
```

检查：

- `devices/<vendor>/<codename>/device.mk` 是否存在。
- SoC、产品名和设备名是否与仓库一致。
- 仓库是否已经有 LK2nd、XNU 和其他设备的参考实现。
- 目标设备是否有可用的 fastboot 和可恢复的原厂 boot 镜像。

当前仓库中的硬件目标是 Xiaomi 13T Pro / Redmi K60 Ultra、Redmi Note 12T Pro、Redmi Note 9 和 Redmi Note 13 Pro+。QEMU virt 只用于主机验证。

**完成结果：** 明确设备、SoC、仓库和产品名，不把其他 SoC 的参数当成目标设备事实。

## 2. 收集硬件输入

从原厂 DTS、固件源码、分区表和设备观测中收集：

- CPU 拓扑、GIC 和定时器。
- DRAM、保留区、framebuffer 和 pstore。
- UFS、GPT、`iosroot` 和 `userdata`。
- 面板、DSI、背光和触控。
- Wi-Fi / 蓝牙、USB、PMIC 和传感器。
- 固件版本、分区大小和 fastboot 行为。

缺失项写进设备页或内部记录，并给出下一项测量。不要用其他设备的寄存器、校准数据或分区布局填补空白。

**完成结果：** 一份带来源的硬件清单和缺失输入列表。

## 3. 建立产品配置

在 `device.mk` 中填写：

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

先只接入让 LK2nd 启动所需的源文件，XNU 设备源文件按阶段追加。

```sh
./build.sh <product> debug --check-deps
./build.sh --list
```

**完成结果：** 产品出现在列表中，依赖检查通过，配置可以被构建系统解析。

## 4. 让 LK2nd 接管

LK2nd 负责早期显示、输入、菜单、日志和 handoff。先完成：

- 内存映射和 framebuffer。
- 串口或 pstore 日志。
- 触摸、按键和启动菜单。
- Android 链式启动路径。

构建和打包见 [构建](/guide/building)、[启动](/guide/booting) 和 [刷机](/guide/flashing)。boot v4 打包需要从设备侧取得的原始 header、`vendor_boot` 和 live FDT。

阶段验收：

- 面板点亮，文本或菜单可见。
- 触摸和按键能操作菜单。
- Android 选项能回到原厂 Android。
- 失败时能看到 LK2nd 日志或 pstore。

**完成结果：** LK2nd 菜单在目标设备上出现，显示、输入和日志可用。

## 5. 接入 XNU handoff

LK2nd 进入 iOS 路径后，准备：

- XNU 内核和 payload。
- `boot_args`、ADT、framebuffer 和 RAM disk 信息。
- `lk_xnu_jump` 所需的 CPU、MMU 和缓存状态。

构建 XNU 和打包 payload：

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

阅读 [启动链](/architecture/boot-chain)、[LK2nd](/architecture/lk2nd) 和 [XNU](/architecture/xnu) 了解 handoff 细节。

阶段验收：

- XNU 入口能执行。
- 早期 trace 能定位失败阶段。
- 内核能挂载根卷并启动 launchd。
- 未通过时记录最后完成的阶段，不连续盲刷。

**完成结果：** XNU 到达 launchd，或得到明确的失败阶段和日志。

## 6. 根卷与用户态

Pearl 当前使用 UFS 上的 `iosroot` 和 HFSX 单根卷。完成：

- 根卷准备和挂载。
- 持久数据路径。
- launchd 和 SpringBoard。
- XNU 控制台环读取。

根卷工具与检查见 [调试](/guide/debugging)。不要在站点或仓库发布 Apple 固件、IPSW、root 镜像、keybag、序列号或校准数据。

**完成结果：** 根卷可挂载，launchd 启动，持久化行为有记录。

## 7. 按依赖顺序适配外设

在 LK2nd 和 XNU 都能启动后，再按依赖顺序接入：

1. 平台与内存。
2. 存储。
3. 显示与背光。
4. 输入。
5. USB。
6. GPU / Metal。
7. Wi-Fi / 蓝牙。
8. 音频、电源、SCP / 传感器。

每一项都要有配置、设备命令、日志和当前边界。未验证的能力写“调试中”或“未实现”，不要写“基本可用”。驱动细节记录在设备页和相关源码中，不再单独维护驱动章节。

**完成结果：** 每个外设都有明确状态和可复现证据。

## 8. 构建、刷入和验证

生成 boot v4、刷入当前 slot，并按 [启动验证顺序](/guide/booting) 检查：

```sh
fastboot devices
fastboot getvar current-slot
fastboot getvar partition-size:boot_a
fastboot flash boot_a <lk-boot-v4.img>
fastboot reboot
```

验证时区分：

- 主机或 QEMU 结果。
- 目标设备的实际启动日志。
- LK2nd 菜单和 pstore。
- XNU 控制台环、CDC 状态和截图。

失败时先读日志，再换镜像。记录镜像哈希、启动阶段、最后一条有效日志和下一步。

**完成结果：** 一份包含镜像哈希、设备日志、已知问题和下一项操作的启动记录。

## 9. 记录与发布

设备页是公开状态的唯一入口。发布前更新：

- 设备名称、硬件模块和当前阶段。
- 已验证功能、当前问题和明确边界。
- 构建入口和证据位置。
- 中英文页面，保持内容对应。

运行站点检查：

```sh
cd site
npm run check
npm run build
```

检查项：

- [ ] `device.mk` 和产品名可解析
- [ ] LK2nd 菜单在设备上出现
- [ ] XNU handoff 和设备日志已记录
- [ ] 根卷和用户态状态明确
- [ ] 外设状态没有超出证据
- [ ] 中英文设备页同步
- [ ] `npm run check` 通过
- [ ] `npm run build` 通过
- [ ] 没有发布 Apple 固件或设备私有数据

**完成结果：** 设备页、源码和日志能够互相验证，站点构建通过，状态可以发布。

## 相关页面

- [设备列表](/devices/)
- [构建](/guide/building)
- [启动](/guide/booting)
- [刷机](/guide/flashing)
- [调试](/guide/debugging)
- [启动链](/architecture/boot-chain)
- [LK2nd](/architecture/lk2nd)
- [XNU](/architecture/xnu)
- [内存](/architecture/memory)
