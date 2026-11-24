---
title: 内存
description: LK2nd 到 XNU 的内存交接、帧缓冲、pstore 和设备保留区。
---

# 内存

<div class="yx-device-head">
  <span class="yx-status host">宿主验证</span>
  <span class="yx-meta">FDT · carveout · framebuffer · pstore</span>
</div>

内存布局以设备 live DT、`memory_map.c` 和 XNU 启动日志为准。页面记录稳定的原则，不把某一版地址当作永久 ABI。

## 交接原则

LK2nd 在跳转 XNU 前必须完成：

- 建立恒等映射并标记 MMIO、DRAM 和帧缓冲的属性。
- 把帧缓冲映射为 Normal Non-cacheable，避免逐字节 Device 访问。
- 收集 UFS、Wi-Fi、GPU、SCP 和 pstore 的保留区。
- 在 FDT / ADT 中发布 XNU 可消费的节点。
- 关闭 MMU 和缓存，满足 XNU 入口要求。

XNU 启动后不再假设这些区域可以复用。大块临时映射应按需建立并释放。

## 保留区

| 区域 | 用途 | 说明 |
| --- | --- | --- |
| 帧缓冲 | LK2nd 控制台和 XNU simplefb | 1080×2460，stride 以实际面板为准 |
| pstore / ramoops | 崩溃和日志 | `device.mk` 记录 console 起点为 `0x48120000` |
| UFS | 根卷与用户数据 | `iosroot`、`userdata` 等分区由 UFS overlay 选择 |
| GPU | GPUEB / Mali | 由 GPUEB 和 GPU 驱动建立 |
| Wi-Fi | SOC7 / WFDMA / EMI | 由 Wi-Fi 运行时和 N9 固件流程建立 |
| SCP | RV55 / sensorhub | `mediatek,SCP-reserved` 等源 DT 范围 |

`device.mk` 还说明：

- 64 字节 cache line。
- 两个 CPU cluster。
- GIC PPI 编号按 MT6895。
- 8 个 PE 必须全部告知 XNU。

这些值来自当前板级配置，修改前要对照 live DT 和硬件手册。

## 用户态内存

XNU 通过 `ml_io_map`、`ml_io_map_wcomb` 等接口映射设备寄存器。大块临时 DMA 或传感器队列不应长期占用 permanent WCOMB 映射，否则可能耗尽固定大小的 `io_submap`。

如果出现分配失败或 panic：

1. 记录 panic 字符串和调用栈。
2. 检查是否在启动早期建立了大块永久映射。
3. 对比 `iosroot` 末尾的 XNU 控制台环。
4. 复现前先恢复上一版 boot。

## 证据

- live DT 与 `/yukino-memory` 节点。
- LK2nd 内存计划日志。
- XNU `build.json` 和启动日志。
- panic / pstore 记录。

## 相关页面

- [启动链](/architecture/boot-chain)
- [LK2nd](/architecture/lk2nd)
- [XNU](/architecture/xnu)
- [输出布局](/reference/output-layout)
