---
title: Redmi Note 13 Pro+
description: Zircon 的 MT6886 编译期配置和当前未实现边界。
---

# Redmi Note 13 Pro+

<div class="yx-device-head">
  <span class="yx-status todo">未实现</span>
  <span class="yx-meta">MT6886 · compile-only</span>
</div>

| 项 | 值 |
| --- | --- |
| 设备 | Redmi Note 13 Pro+ |
| 代号 | `zircon` |
| SoC | MediaTek MT6886 / Dimensity 7200-Ultra |
| 配置 | `devices/xiaomi/zircon/device.mk` |
| 仓库 | `YukinoXNU-Zircon` |
| 状态 | <span class="yx-status todo">未实现</span> |

::: danger 不要把它当作已支持设备
Zircon 仓库当前只有编译期产品配置和平台骨架。没有已实现的 MT6886 硬件支持，也没有设备启动或 iOS 用户态结论。
:::

## 当前内容

仓库中的 Zircon 文档记录：

- 产品发现和配置解析已经接入构建系统。
- MT6886 平台只有编译期骨架。
- XNU 源码基线已固定。
- 保留了 corot 配置作为参考，但不能复制 MT6985 的寄存器或内存布局。

仓库文档入口：

```text
docs/architecture/ROADMAP.md
docs/architecture/MT6886-PORTING-MAP.md
docs/hardware/MT6886.md
docs/progress/STATUS.md
```

## 构建

在 `YukinoXNU-Zircon` 仓库根目录：

```sh
./build.sh --list
./build.sh zircon release --dry-run
```

主机编译可以在工具链准备完成后运行，但这只是宿主构建结果，不代表设备可以启动。

## 当前边界

- 没有实机启动链验证。
- 没有 LK2nd 到 XNU handoff。
- 没有 iOS 或 macOS 用户态。
- 没有 MT6886 的运行时硬件值。
- 不把 corot / MT6985 的配置当作 Zircon 的默认值。

## 相关页面

- [设备列表](/devices/)
- [构建](/guide/building)
- [启动链](/architecture/boot-chain)
- [XNU](/architecture/xnu)
