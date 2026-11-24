---
title: LK2nd
description: Yukino-XNU 自建 LK2nd 的菜单、显示、输入、MMU 和 XNU handoff。
---

# LK2nd

<div class="yx-device-head">
  <span class="yx-status verified">已验证</span>
  <span class="yx-meta">application/ · simplefb · memu · xnu</span>
</div>

LK2nd 是 Yukino-XNU 自己维护的早期引导环境。它不是厂商 LK 的配置封装，也不是 UniXNU 的 BootShim。

## 模块

`device.mk` 中的 LK2nd 模块包括：

| 模块 | 作用 |
| --- | --- |
| `runtime` | 基础运行时 |
| `fdt` | 设备树读取与节点发布 |
| `memory` | 早期内存计划 |
| `entropy` | 随机数与安全启动辅助 |
| `pstore` | 崩溃和日志持久化 |
| `log` | LK2nd 日志 |
| `cpu` | CPU、异常和 MMU |
| `font` / `simplefb` | 文本与帧缓冲控制台 |
| `memu` | 启动菜单 |
| `spmi` | PMIC 访问 |
| `xnu` | XNU handoff |

具体源文件见 `application/` 和 `devices/mediatek/xiaomi-pearl/device.mk`。

## 启动菜单

当前菜单行为：

- 默认选择 Android，保留 10 秒倒计时。
- 手动选择 iOS 后进入 XNU。
- 高级选项由当前实现决定。
- 显示和触摸在 LK2nd 阶段即可用。

菜单不会在未选择时无限等待。倒计时结束后进入默认项。

## 显示与控制台

LK2nd 使用 simplefb 控制台：

- 面板 1080×2460。
- 文本区按当前字体和行高计算。
- 突发日志合并刷新，减少逐行滚动开销。
- 帧缓冲使用 Normal Non-cacheable 映射，减少 Device 内存访问的滚动成本。

XNU handoff 前必须恢复 MMU 和缓存状态。当前入口要求 `SCTLR.M=0`、`C=0`。

## 输入

- 触摸：Novatek，LK2nd 阶段加载固件并映射触点。
- 按键：音量、电源等物理键。
- 输入事件用于菜单导航和确认。

触摸和 XNU 阶段共用同一套坐标与电源策略

## XNU handoff

LK2nd 负责：

- 准备 FDT、内存保留区和帧缓冲信息。
- 把 XNU payload 放入可加载位置。
- 关闭 MMU 和缓存。
- 跳转到 XNU 入口。

失败时优先读取 LK2nd 日志、pstore 和帧缓冲上的早期阶段标记。

## 边界

- Android 链式启动已验证。recovery 路径不作为当前承诺。
- LK2nd 不实现完整 GPU 或 Wi-Fi 协议栈。
- LK2nd 不负责用户态、dyld 或 SpringBoard。
- 菜单和高级选项可能随 bring-up 调整，不视为稳定 ABI。

## 相关页面

- [启动链](/architecture/boot-chain)
- [内存](/architecture/memory)
