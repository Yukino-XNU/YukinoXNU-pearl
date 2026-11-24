---
title: 刷机
description: Yukino-XNU 的 fastboot 检查、boot 分区写入和恢复流程。
---

# 刷机

<div class="yx-device-head">
  <span class="yx-status verified">已验证</span>
  <span class="yx-meta">fastboot · boot_a / boot_b · 64 MiB</span>
</div>

::: danger 先确认设备和分区
错误的分区、镜像或 slot 可能导致设备无法启动。刷机前确认设备代号、当前 slot 和 boot 分区大小。不要写入 modem、persist、nvdata 或任何 Apple 分区。
:::

## 进入 fastboot

```sh
adb reboot bootloader
fastboot devices
```

如果 `fastboot devices` 看不到设备，先检查 USB 线、权限和 udev 规则。

## 检查分区

```sh
fastboot getvar current-slot
fastboot getvar partition-size:boot_a
fastboot getvar partition-size:boot_b
```

Pearl 实测的 boot 分区大小为 64 MiB。其他设备用 `fastboot getvar partition-size` 读取实际限制。镜像必须小于分区大小。

## 写入当前 slot

假设当前 slot 是 `a`：

```sh
fastboot flash boot_a <lk-boot-v4.img>
fastboot reboot
```

如果当前 slot 是 `b`，写入 `boot_b`。不要为了刷 boot 随意切换 slot。

::: warning 不支持临时启动
Pearl 实测的 fastboot 路径不支持 `fastboot boot <image>` 临时启动。必须把镜像写入当前 boot 分区，再重启验证。其他设备以各自 fastboot 行为为准。
:::

## 恢复 Android

准备可启动的 Android boot 镜像，写入同一个 slot：

```sh
fastboot flash boot_a <stock-or-android-boot>.img
fastboot reboot
```

恢复镜像只用于本地测试。不要把厂商镜像提交到仓库或站点。

## 验证

- 设备能进入 LK2nd 菜单。
- 选择 Android 能回到 Android。
- 选择 iOS 能进入 XNU。
- 失败时按 [调试](/guide/debugging) 读取日志。

## 相关页面

- [构建](/guide/building)
- [启动](/guide/booting)
- [调试](/guide/debugging)
