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
- XNU 启动到 SpringBoard。
- USB CDC 控制台、状态读取、截图和文件读取。
- HFSX 264G 单根卷，持久数据可用。
- GPU / Metal 部分渲染路径。

::: warning 状态边界
“当前可用”表示功能路径已经跑通，不表示系统适合日常使用。壁纸、部分系统合成、Wi-Fi 和帧稳定性仍在调试。
:::

## 当前问题

- 壁纸选择为 `none`，PosterBoard 尚未渲染默认壁纸。
- WidgetRenderer 扩展显示 `Waiting...`。
- 帧率与 commit-to-complete 延迟仍有优化空间。
- GPU / Metal 的系统合成和部分滤镜不稳定。
- Wi-Fi 的 N9 / WFDMA 运行时仍在调试，未宣称联网可用。

## 硬件

| 模块 | 信息 | 状态 |
| --- | --- | --- |
| 显示 | 1080×2460，DSI，407 DPI | <span class="yx-status verified">已验证</span> |
| 触摸 | Novatek NVT，固件下载与坐标映射 | <span class="yx-status verified">已验证</span> |
| 存储 | UFS，`iosroot` 上的 HFSX 单根卷 | <span class="yx-status verified">已验证</span> |
| GPU | Mali-G610，PanVK / Panthor 路径 | <span class="yx-status wip">调试中</span> |
| USB | MediaTek MTU3，CDC 控制台 | <span class="yx-status verified">已验证</span> |
| Wi-Fi | MT6639 / SOC7_0，WFDMA | <span class="yx-status wip">调试中</span> |
| 电源 | MT6375 / BQ28Z610 | <span class="yx-status wip">调试中</span> |
| 音频 | TFA9873，AFE / I2S 路径 | <span class="yx-status wip">调试中</span> |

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
