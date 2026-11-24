---
title: Xiaomi 13T Pro / Redmi K60 Ultra
description: Yukino-XNU 的 corot 设备配置、SoC、显示和当前实现边界。
---

# Xiaomi 13T Pro / Redmi K60 Ultra

<div class="yx-device-head">
  <span class="yx-status wip">调试中</span>
  <span class="yx-meta">MT6985 · 1220×2712</span>
</div>

| 项 | 值 |
| --- | --- |
| 设备 | Xiaomi 13T Pro / Redmi K60 Ultra |
| 代号 | `corot` |
| SoC | MediaTek MT6985 |
| 显示 | 1220×2712，446 DPI |
| 触摸 | Goodix 路径 |
| 电源 | BQ28Z610 / MT6375 |
| Wi-Fi | MT6639 路径 |
| 根卷测试配置 | `userdata` |
| 主仓库 | `YukinoXNU` |
| 状态 | <span class="yx-status wip">调试中</span> |

::: info 设备范围
本页记录仓库中的 corot 设备配置。站点不宣称 corot 的用户态或外设已经在实机验证；具体结论以仓库日志和构建记录为准。
:::

## 仓库内容

`devices/mediatek/xiaomi-corot/` 包含：

- 早期内存映射和 framebuffer。
- 输入、Goodix 触摸和按键路径。
- BQ28Z610 / MT6375 电源路径。
- MT6639 Wi-Fi 设备路径。
- XNU 原生设备源文件和 native touch patch。
- `device.mk` 产品配置。

主仓库的 `YukinoXNU` 还包含 LK2nd 菜单、Miuix selector 和通用 XNU 构建系统。

## 构建

在 `YukinoXNU` 仓库根目录：

```sh
./build.sh --list
./build.sh xiaomi-corot debug
```

XNU 构建：

```sh
python3 build/xnu-linux.py kernel \
  --device-config devices/mediatek/xiaomi-corot/device.mk \
  --out out/xiaomi-corot/xnu/linux \
  --jobs 8
```

具体依赖、boot v4 打包和刷机步骤见 [构建](/guide/building)、[启动](/guide/booting) 和 [刷机](/guide/flashing)。

## 当前边界

- 设备配置和驱动源码存在，不等于用户态已经稳定。
- 显示、触摸、电源和 Wi-Fi 的最终状态以设备日志为准。
- 不复制 Pearl 或其他设备的寄存器、面板或校准数据。
- 未在站点声明 corot 的 GPU、Wi-Fi 或 SpringBoard 已完成。

## 相关页面

- [设备列表](/devices/)
- [启动链](/architecture/boot-chain)
- [XNU](/architecture/xnu)
- [构建](/guide/building)
