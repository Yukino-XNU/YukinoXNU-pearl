---
title: Redmi Note 12T Pro
description: Pearl 的硬件、当前可用功能、已知问题和构建入口。
---

# Redmi Note 12T Pro

<div class="yx-device-head">
  <span class="yx-status wip">实验性 bring-up</span>
  <span class="yx-meta">iOS 16.7.16 (20H392) · d22ap</span>
</div>

Pearl 是当前功能最完整的验证设备。本页固定对应 Redmi Note 12T Pro。

| 项 | 值 |
| --- | --- |
| 设备 | Redmi Note 12T Pro |
| 代号 | `pearl` |
| 型号 | 23054RA19C |
| SoC | MediaTek MT6895 |
| CPU | 4× Cortex-A78 + 4× Cortex-A55 |
| GPU | Mali-G610 |
| iOS | 16.7.16 (20H392) |
| 设备类 | `d22ap` / `iPhone15,3` |
| 状态 | 实验性 bring-up |

## 当前可用

- LK2nd 启动菜单、显示、触摸和按键。
- XNU 启动到 SpringBoard（支持 120Hz 显示刷新率、3 簇 CPU 与 Mali-G610 DVFS 调频）。
- USB CDC 控制台、状态读取、截图和文件读取。
- HFSX / APFS 持久化数据卷（`YukinoStore`）可用。
- GPU / Metal 渲染路径可用。
- MT6375 USB-PD 3.0 PPS 与 SC8551 2:1 电荷泵快充闭环路径。
- 音频输出（TFA9873 扬声器 + `PearlAudio.driver`）与 AW86927 线性马达硬件驱动（`/dev/pearl-haptic`，设置触感页面与 `VirtualAudioDevice_Actuator` 已注册）。
- MT6637 蓝牙 HCI 桥接与固件加载路径。

::: warning 状态边界
“当前可用”表示功能路径已经跑通，不表示系统适合日常使用。Wi-Fi 联网、基带 SIM1/射频入网、iOS 铃声实际触感回放与 CommCenter 运行时仍在调试。
:::

## 当前问题

- 壁纸选择为 `none`，PosterBoard 尚未渲染默认壁纸。
- WidgetRenderer 扩展显示 `Waiting...`。
- Wi-Fi 的 N9 / WFDMA 运行时仍在调试，未宣称联网可用。
- MT6895 MD1 基带已启动至 `READY (state=4)`，完成 `FS_OPEN_DIR` / `drdi=3`、RPC 与 MIPC 会话握手（`AT+EGMR` / `AT+EMDVER?` / `0x050F` 卡槽检测有响应），但 SIM1 仍处于未初始化状态（`+ESIMS: 255`），射频入网与 CommCenter 仍在调试。
- 触感马达硬件驱动与 `VirtualAudioDevice_Actuator` HAL 设备已注册，但 iOS 铃声/系统触感实际发振回放仍待验证。

## 硬件

| 模块 | 信息 | 状态 |
| --- | --- | --- |
| 显示 | 1080×2460，DSI，407 DPI，120Hz | <span class="yx-status verified">已验证</span> |
| 触摸 | Novatek NVT，固件下载与坐标映射 | <span class="yx-status verified">已验证</span> |
| 存储 | UFS，`iosroot` 根卷与 `YukinoStore` 持久卷 | <span class="yx-status verified">已验证</span> |
| CPU / GPU DVFS | MT6895 3 簇调度调频 + Mali-G610 TOP/STACK DVFS | <span class="yx-status verified">已验证</span> |
| GPU | Mali-G610，PanVK / Panthor 路径 | <span class="yx-status wip">调试中</span> |
| USB | MediaTek MTU3，CDC 控制台 | <span class="yx-status verified">已验证</span> |
| 电源 / 快充 | MT6375 PD3.0 PPS + SC8551 2:1 电荷泵 + BQ28Z610 | <span class="yx-status wip">调试中</span> |
| 音频 | TFA9873，AFE / I2S + `PearlAudio.driver` | <span class="yx-status wip">调试中</span> |
| 线性马达 / 触感 | AW86927 LRA + `VirtualAudioDevice_Actuator` HAL 桥接 | <span class="yx-status wip">调试中</span> |
| 蓝牙 | MT6637 BGF / HCI 桥接 | <span class="yx-status wip">调试中</span> |
| Wi-Fi | MT6639 / SOC7_0，WFDMA | <span class="yx-status wip">调试中</span> |
| 基带 | MT6895 MD1（CCIF / RPC / FS / MIPC / DPMAIF） | <span class="yx-status wip">调试中</span> |

## 启动链

```text
Android boot v4
  -> LK2nd
  -> XNU
  -> launchd
  -> SpringBoard
```

LK2nd 负责早期显示、输入、菜单和 handoff。XNU 从 `iosroot` 加载用户态，通过 launchd 启动 SpringBoard。详细 handoff 见 [启动链](/architecture/boot-chain) 和 [LK2nd](/architecture/lk2nd)。

## 构建

从仓库根目录执行：

```sh
./build.sh --list
./build.sh xiaomi-pearl debug
```

XNU 单独构建：

```sh
python3 build/xnu-linux.py kernel \
  --device-config devices/mediatek/xiaomi-pearl/device.mk \
  --out out/xiaomi-pearl/xnu/linux \
  --jobs 8
```

boot v4 打包、刷入和日志流程见 [构建](/guide/building)、[启动](/guide/booting) 与 [调试](/guide/debugging)。实际路径以构建日志为准。

## 证据

设备结论应附以下任一证据：

- LK2nd 串口日志或 pstore / ramoops 记录。
- CDC 控制台输出或截图。
- XNU 启动日志、构建哈希或 `build.json`。
- 可复现的宿主命令与完整提交号。

::: danger 不发布的材料
不要把 Apple 固件、IPSW、root 镜像、keybag、序列号、MAC 地址或校准数据复制到站点。日志与截图只发布可以公开的部分。
:::

## 相关页面

- [启动参数](/reference/boot-arguments)
