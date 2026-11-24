---
title: XNU
description: 联发科设备上的原生 XNU 构建、设备层和用户态启动。
---

# XNU

<div class="yx-device-head">
  <span class="yx-status verified">已验证</span>
  <span class="yx-meta">MediaTek · iOS 16.7.16 · Pearl 当前配置</span>
</div>

Yukino-XNU 使用原生 XNU 源码和本地补丁系列，在 Linux 宿主机上构建 ARM64 kernel。目标不是模拟 iOS，而是让 XNU 在联发科设备上直接运行。

## 设备配置

当前仓库中的硬件设备配置：

| 设备 | 配置路径 | 当前阶段 |
| --- | --- | --- |
| corot | `devices/mediatek/xiaomi-corot/device.mk` | 调试中 |
| Pearl | `devices/mediatek/xiaomi-pearl/device.mk` | 当前最完整验证样本 |
| cannon | `devices/mediatek/xiaomi-cannon/device.mk` | 早期 CPU/GIC/console |
| zircon | `devices/xiaomi/zircon/device.mk` | 编译期配置，未实现 |

### Pearl 配置

`devices/mediatek/xiaomi-pearl/device.mk` 中的关键项：

| 项 | 值 |
| --- | --- |
| SoC | `MT6895` |
| 产品 | `xiaomi-pearl` / `pearl` |
| CPU | 8 个 PE，4× Cortex-A78 + 4× Cortex-A55 |
| 机器配置 | `VMAPPLE` + Pearl board 配置 |
| 设备类 | `d22ap` / `iPhone15,3` |
| OS profile | `ios-16.7.16-20H392` |
| 根分区 | `iosroot` |

## 构建

```sh
python3 build/xnu-linux.py kernel \
  --device-config <device-config> \
  --out out/<product>/xnu/linux \
  --jobs 8
```

构建器会：

- 准备固定版本的 XNU 源码。
- 应用有序补丁系列。
- 按 `device.mk` 选择设备层源文件。
- 生成 kernel、ADT、build 元数据和 prelink 所需输入。

输出路径和哈希以 `build.json` 与构建日志为准。

## 设备层

Pearl 的设备层覆盖当前最完整的实现样本：

| 领域 | 主要源文件 |
| --- | --- |
| 显示 | `xnu_display.c`、`application/display/` |
| 触摸 | `xnu_touch.c`、`application/touch/` |
| 按键 | `xnu_buttons.c` |
| USB CDC | `xnu_cdc_control.c`、`application/include/lk/pearl_cdc_control.h` |
| 存储 | `kernel_storage.c`、UFS overlay |
| GPU | `xnu_gpu.c`、`xnu_gpueb.c`、`xnu_csf.c`、`application/gpu/` |
| Wi-Fi | `xnu_wifi*.c`、`application/wifi/` |
| 电源 | `xnu_power.c`、`application/power/` |
| 音频 | `xnu_audio.c`、`application/audio/` |
| SCP / 传感器 | `xnu_scp.c`、`scp_protocol.c`、`sensor_values.c` |

这些文件只表示当前实现路径，不表示每个子系统都已经稳定。corot、cannon 和 zircon 使用各自目录下的设备源文件，不能直接复用 Pearl 的硬件值。

## 用户态

Pearl 的当前路径是 XNU 从 `iosroot` 读取系统卷，启动 launchd，再由 launchd 启动 SpringBoard、backboardd、mediaserverd 等进程。其他设备的用户态阶段见各自设备页。

用户态相关问题需要区分：

- 内核没有启动到 launchd。
- launchd 启动但 SpringBoard 未出现。
- SpringBoard 出现但显示、GPU、Wi-Fi 或壁纸异常。

每一层的日志通道不同，见 [调试](/guide/debugging)。

## 当前边界

- 系统合成、GPU 滤镜和帧提交仍在调试。
- 壁纸和 PosterBoard 未完成。
- Wi-Fi 未宣称联网可用。
- 不是“完整 iOS”，也不是日常可用系统。
- 站点不把 Pearl 的验证结果自动套用到 corot、cannon 或 zircon。
- 不发布 Apple 固件、IPSW 或用户态镜像。

## 相关页面

- [启动链](/architecture/boot-chain)
- [内存](/architecture/memory)
- [启动参数](/reference/boot-arguments)
