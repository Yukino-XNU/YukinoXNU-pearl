---
title: Redmi Note 9
description: Cannon 的 MT6853 早期 bring-up、显示、触摸和当前边界。
---

# Redmi Note 9

<div class="yx-device-head">
  <span class="yx-status wip">调试中</span>
  <span class="yx-meta">MT6853 · 1080×2340</span>
</div>

| 项 | 值 |
| --- | --- |
| 设备 | Redmi Note 9 |
| 型号 | M2007J22C |
| 代号 | `cannon` |
| SoC | MediaTek MT6853 |
| 显示 | 1080×2340，384 DPI |
| 触摸 | Novatek 路径 |
| 启动格式 | Android header v2 |
| 状态 | <span class="yx-status wip">调试中</span> |

::: warning 当前阶段
Cannon 是早期 bring-up 配置。仓库明确记录当前只有 native CPU/GIC/console profile，尚无根存储和 iOS 用户态。
:::

## 当前内容

`devices/mediatek/xiaomi-cannon/` 包含：

- 早期内存映射和 framebuffer。
- CPU/GIC/console 初始配置。
- Novatek 触摸初始化路径。
- Novatek 固件和按键相关源文件。
- `device.mk` 产品配置。

当前不包含：

- 可用的根卷和持久化存储。
- iOS 用户态或 SpringBoard。
- 已在站点声明的 GPU、Wi-Fi 或音频完成状态。

## 构建

在 `YukinoXNU-Cannon` 仓库根目录：

```sh
./build.sh --list
./build.sh xiaomi-cannon debug
```

Cannon 仓库同时保留 corot 配置供参考，但不要把 corot 的硬件参数当成 Cannon 的事实。

## 当前边界

- 只按仓库中的 CPU/GIC/console profile 描述当前阶段。
- 触摸固件和 Novatek 路径存在，不代表整机输入已验证。
- 不发布固件、校准数据、序列号或 MAC 地址。
- 用户态、GPU、Wi-Fi 和存储状态见后续设备日志。

## 相关页面

- [设备列表](/devices/)
- [构建](/guide/building)
- [调试](/guide/debugging)
