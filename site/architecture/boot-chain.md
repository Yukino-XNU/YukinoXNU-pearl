---
title: 启动链
description: Yukino-XNU 从 Android bootloader 到 iOS 用户态的六层启动链。
---

# 启动链

Yukino-XNU 不使用 OpenCore 或 UEFI。它把自建 LK2nd 放进 Android boot v4 的 kernel 区，把 XNU payload 放进 ramdisk 区。设备 bootloader 启动 boot 分区，LK2nd 接管显示、输入和菜单，再把 XNU 送入内核。

当前设备验证路径是 Pearl 的 iOS 16.7.16 用户态。macOS 是同一 XNU bring-up 的长期目标，尚未在设备上验证。

## 启动链图

<div class="yx-flow" role="group" aria-label="Yukino-XNU 启动链：从 Android bootloader 到 iOS 用户态">
  <div class="yx-flow-node">
    <span class="yx-flow-layer">01 · BOOTLOADER</span>
    <strong>Android bootloader</strong>
    <small>读取当前 slot 的 boot 分区</small>
  </div>
  <div class="yx-flow-edge"><span>boot_a / boot_b</span></div>
  <div class="yx-flow-node">
    <span class="yx-flow-layer">02 · BOOT IMAGE</span>
    <strong>Android boot v4</strong>
    <small>kernel: LK2nd · ramdisk: XNU payload · vendor_boot 保持原厂</small>
  </div>
  <div class="yx-flow-edge"><span>跳转 LK2nd</span></div>
  <div class="yx-flow-node">
    <span class="yx-flow-layer">03 · LK2nd</span>
    <strong>LK2nd 启动环境</strong>
    <small>显示、触摸、按键、串口、启动菜单、Android 链式启动</small>
  </div>
  <div class="yx-flow-edge"><span>选择 iOS</span></div>
  <div class="yx-flow-node">
    <span class="yx-flow-layer">04 · HANDOFF</span>
    <strong>LK2nd XNU handoff</strong>
    <small>boot_args、ADT、framebuffer、payload 校验、M=C=0</small>
  </div>
  <div class="yx-flow-edge"><span>lk_xnu_jump</span></div>
  <div class="yx-flow-node">
    <span class="yx-flow-layer">05 · KERNEL</span>
    <strong>打过补丁的 XNU</strong>
    <small>IOKit、BSD、平台驱动、UFS 根卷</small>
  </div>
  <div class="yx-flow-edge"><span>挂载 iosroot / launchd</span></div>
  <div class="yx-flow-node is-final">
    <span class="yx-flow-layer">06 · USERLAND</span>
    <strong>iOS 用户态</strong>
    <small>HFSX 根卷 → launchd → SpringBoard</small>
  </div>
</div>

::: info Android 分支
LK2nd 菜单同时提供 Android 链式启动。选择 Android 时，LK2nd 进入原厂 Android kernel 和 vendor_boot，不经过 XNU。
:::

## 六层结构

| 层 | 本项目实现 | 产物与交接 |
| --- | --- | --- |
| 1. Bootloader | Android bootloader | 读取当前 slot 的 boot 分区 |
| 2. Boot image | Android boot v4 | LK2nd 作为 kernel，XNU payload 作为 ramdisk |
| 3. LK2nd | `application/` 中的 C 与 AArch64 汇编 | 显示、输入、菜单、Android 链式启动 |
| 4. Handoff | `application/xnu/` | `boot_args`、ADT、payload 校验、跳转 |
| 5. Kernel | 打过补丁的原生 XNU | IOKit、BSD、设备驱动、根卷 |
| 6. Userland | HFSX `iosroot` | launchd、SpringBoard、iOS 16.7.16 用户态 |

## 项目构成

| 部分 | 实现 | 位置 |
| --- | --- | --- |
| LK2nd | C + AArch64 汇编 | `application/` |
| XNU | Apple XNU 源码 + 本地补丁 | `xnu/`、`devices/mediatek/*/xnu/` |
| 构建 | Python 3 + GNU make + shell | `build/` |
| iOS 用户态 | iOS 16.7.16 HFSX 根卷 | `iosroot` |
| 文档站 | VitePress + Markdown | `site/` |

## 建议阅读

按启动顺序阅读这些文件，可以更快理解实际实现：

1. `build/pack-boot-v4.py`：Android boot v4 的 header、kernel、ramdisk 和 vendor_boot 处理。
2. `build/pack-xnu.py`：XNU payload 容器和启动参数打包。
3. `application/main.c`：LK2nd 入口、内存计划、菜单和 XNU 准备流程。
4. `application/xnu/prepare.c`：`boot_args`、ADT、framebuffer 和 payload 校验。
5. `application/xnu/entry.S`：EL1 / EL2 到 XNU 的跳转。
6. `application/memu/android.c`：Android 链式启动。
7. `application/xnu/kernel_*.c`：XNU 平台驱动、UFS、framebuffer 和 surface 路径。
8. `build/prepare-ios-root.py`：iOS 根卷准备。

## Boot v4 细节

`build/pack-boot-v4.py` 从设备侧捕获的原始 header 和 `vendor_boot` 生成镜像：

- 保留原始 header 页中的 `os_version`、cmdline 和保留字段。
- 重写 `kernel_size`、`ramdisk_size`、`header_version`、`header_size` 和 `signature_size`。
- LK2nd 作为 kernel，XNU payload 作为 ramdisk。
- `vendor_boot` 的 DT 表保持不变。
- 不复制、不伪造 AVB 签名。

这些行为是本地打包约定，不代表绕过安全启动或验证链。

## 证据边界

启动链状态标注为“已验证”，依据是：

- LK2nd 菜单和显示的实际设备输出。
- XNU 到达 launchd 和 SpringBoard 的设备日志。
- CDC 控制台、截图和 XNU 控制台环。

启动成功不代表 GPU 合成、Wi-Fi、壁纸或日常稳定性已经解决。各子系统状态见 [设备页](/devices/)。

## 相关页面

- [构建](/guide/building)
- [启动](/guide/booting)
- [LK2nd](/architecture/lk2nd)
- [XNU](/architecture/xnu)
- [内存](/architecture/memory)
- [调试](/guide/debugging)
