---
title: 调试
description: LK2nd 串口、XNU 控制台环、CDC 控制台和截图工具。
---

# 调试

<div class="yx-device-head">
  <span class="yx-status verified">已验证</span>
  <span class="yx-meta">CDC · pstore · ramoops · 串口</span>
</div>


::: info 设备范围
本页命令以 Redmi Note 12T Pro（Pearl）为例。
:::

先确定失败阶段，再选择日志通道。不要在未读取日志的情况下连续更换镜像。

## CDC 控制台

XNU 用户态启动后，Pearl 暴露一个 CDC 设备：

```text
/dev/serial/by-id/usb-MediaTek_Pearl_XNU_Serial_0001-if00
```

常用控制：

```sh
python3 build/pearl-cdc-control.py hello
python3 build/pearl-cdc-control.py status
python3 build/pearl-cdc-control.py bootargs
python3 build/pearl-cdc-control.py version
python3 build/pearl-cdc-control.py uptime
python3 build/pearl-cdc-control.py diag
```

截图：

```sh
python3 build/pearl-cdc-control.py screenshot --output out/pearl/cdc-screen.png
```

文件读取：

```sh
python3 build/pearl-cdc-control.py stat /private/var/tmp/example.log
python3 build/pearl-cdc-control.py readfile /private/var/tmp/example.log 0 256
```

工具只在已经打开的 CDC 设备上工作，不重试有副作用的操作。具体参数以 `--help` 为准。

::: warning 串口和截图可能包含隐私
日志、截图和文件内容可能包含设备标识或用户数据。发布前删除序列号、MAC 地址、账号和设备唯一标识。
:::

## XNU 控制台环

XNU 控制台在 `iosroot` 末尾维护一个 200 MiB 的环形文本区。可以在 Android（`adb root`）或 TWRP 中读取：

```sh
python3 tools/xnu-log-fetch.py --output out/pearl/xnu-console.log
```

参数：

```sh
python3 tools/xnu-log-fetch.py \
  --serial <fastboot-serial> \
  --partition iosroot \
  --output out/pearl/xnu-console.log
```

只提取当前启动对应的字节范围，不复制整个分区。

## LK2nd 日志

LK2nd 阶段可以：

- 直接读取串口输出。
- 读取 pstore / ramoops 记录。
- 对停止的 LK2nd RAM 快照运行：

```sh
python3 build/read-log.py <snapshot> --json
```

需要确认快照包含有效的 `YXLKLOG1` 记录。

## pstore / ramoops

Pearl 的 pstore 记录由设备树和内核参数提供。读取时注意：

- 选择当前启动对应的记录。
- 不要把整段 pstore 直接发布。
- 崩溃日志可能包含内存地址和用户数据。

## 常见检查顺序

1. fastboot 是否能识别设备。
2. boot 镜像大小是否超过分区限制。
3. LK2nd 菜单是否出现。
4. LK2nd 是否触发异常或看门狗。
5. XNU payload 是否被加载。
6. XNU 是否到达 launchd。
7. CDC 是否可用。

## 相关页面

- [启动](/guide/booting)
- [刷机](/guide/flashing)
- [命令](/reference/commands)
- [输出布局](/reference/output-layout)
