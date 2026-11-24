---
title: 设备
description: Yukino-XNU 的联发科设备列表、当前阶段和状态定义。
---

# 设备

Yukino-XNU 目前在 4 个联发科硬件目标上维护设备配置，另有一个 QEMU virt 验证环境。不同仓库的推进阶段不同，页面按实际配置和可复现证据标注。

| 设备 | 状态 | 页面 |
| --- | --- | --- |
| Xiaomi 13T Pro / Redmi K60 Ultra | <span class="yx-status wip">调试中</span> | [查看](/devices/corot) |
| Redmi Note 12T Pro | <span class="yx-status wip">调试中</span> | [查看](/devices/pearl) |
| Redmi Note 9 | <span class="yx-status wip">调试中</span> | [查看](/devices/cannon) |
| Redmi Note 13 Pro+ | <span class="yx-status todo">未实现</span> | [查看](/devices/zircon) |
| QEMU virt | <span class="yx-status host">宿主验证</span> | [查看](/devices/qemu-virt) |

## 仓库与设备对应

| 仓库 | 设备配置 | 说明 |
| --- | --- | --- |
| `YukinoXNU` | `xiaomi-corot` | 主仓库，corot 和通用构建系统 |
| `YukinoXNU-pearl` | `xiaomi-pearl` | Pearl 设备仓库 |
| `YukinoXNU-Cannon` | `xiaomi-cannon` | Cannon 早期 bring-up，保留 corot 参考 |
| `YukinoXNU-Zircon` | `zircon` | MT6886 编译期配置，尚无硬件支持 |
| `YukinoXNU-Cezanne` | `xiaomi-corot` | corot 的实验仓库，不单独计设备 |
| `YukinoXNU-Rothko` | 无 | 空仓库，尚无设备配置 |

`Rothko` 当前没有 `device.mk`，因此不列为设备。`Cezanne` 复用 corot 配置，也不单独计设备。

## 状态说明

| 状态 | 含义 |
| --- | --- |
| <span class="yx-status verified">已验证</span> | 有设备命令、串口日志、截图或构建哈希作为证据 |
| <span class="yx-status host">宿主验证</span> | 只在宿主或 QEMU 上验证，尚未在目标设备复现 |
| <span class="yx-status wip">调试中</span> | 代码和实验路径存在，结论尚不稳定 |
| <span class="yx-status todo">未实现</span> | 当前没有可用实现 |
| <span class="yx-status na">不适用</span> | 设备没有该硬件，或范围外 |

## 页面范围

- 设备页只写该设备的配置、当前实现和明确边界。
- 设备专属参数不要复制到别的 SoC。MT6985、MT6895、MT6853 和 MT6886 不能共用寄存器或内存布局。
- 未验证的功能写“调试中”或“未实现”，不写“基本可用”。

## 新增设备页

Yukino-XNU 不使用设备记录生成器。新增设备时：

1. 确认仓库中存在该设备的 `device.mk`。
2. 在 `site/devices/` 下创建手写 Markdown 页面。
3. 在本页表格和 `config.mts` 的 `/devices/` sidebar 中加入链接。
4. 只写已经复现的状态，并给出证据边界。
5. 完整流程见 [设备移植流程](/guide/porting-flow)。
6. 运行 `npm run check` 和 `npm run build`。
