---
title: 启动参数
description: XNU 和当前设备层解析的常用启动参数。
---

# 启动参数

启动参数通过 `pack-xnu.py` 的 `--command-line` 写入 payload：

```sh
python3 build/pack-xnu.py \
  --kernel out/<product>/xnu/linux/kernel \
  --command-line "-v serial=1" \
  --output out/<codename>/payload/xnu-payload.bin
```

参数由 XNU 和各设备层源码解析。页表只列常用项，能否生效以当前源码为准。

::: info 设备范围
下面的参数表主要来自 Pearl / MT6895 的当前设备层。corot、cannon 和 zircon 的可用参数以各自 `device.mk` 与源码为准，不要跨设备复制调试组合。
:::

## 启动与日志

| 参数 | 用途 |
| --- | --- |
| `-v` | 详细内核日志 |
| `serial=1` | 选择串口控制台 |
| `-s` | 单用户或调试启动 |
| `-x` | 安全模式 |
| `pearllog` | Pearl 日志开关 |
| `pearllog_dump` | 转储 Pearl 日志 |
| `yukino-crash-log` | 崩溃日志路径或开关 |
| `wdt` | 看门狗相关设置 |
| `maxmem` | 限制可用内存 |

## 存储与根卷

| 参数 | 用途 |
| --- | --- |
| `rootdev` | 根设备 |
| `ufsroot` | UFS 根分区 |
| `ufsrw=1` | 根卷可写 |
| `ufswait` | UFS 等待策略 |
| `ufscache` | 缓存策略 |
| `yukino-root-rw=1` | 根卷读写 |
| `yukino-unsealed-root=1` | 未封装根卷 |
| `apfs_*` | APFS 实验参数，使用前先读源码 |

## 显示

| 参数 | 用途 |
| --- | --- |
| `disp-probe=1` | 显示探针 |
| `pearlfb_probe_surfaces=1` | surface 路径日志 |
| `pearlfb_trace=1` | 帧缓冲跟踪 |
| `pearlfb_native=1` | 原生帧缓冲路径 |
| `pearlfb_fallback=1` | 回退路径 |
| `pearlfb_hz` / `panel-hz` | 刷新率选择 |
| `fb-vblank` | vblank 行为 |
| `pearlfb_console_off=1` | 关闭帧缓冲控制台 |
| `pearlfb_noconsole=1` | 不使用帧缓冲控制台 |

## GPU 与 Metal

| 参数 | 用途 |
| --- | --- |
| `yukino-gpu-probe=1` | GPU 探针 |
| `yukino-metal-replace=1` | Metal 前端替换实验 |
| `mali-test=1` | GPU 测试路径 |
| `mali-sample=1` | 采样或读回测试 |
| `mali-sync=1` | 同步路径 |
| `mali-contig` | 连续内存策略 |
| `mali-pool` | 内存池 |
| `mali-libs` | 用户态库路径 |
| `mali-blocks` | block 布局 |
| `mali-bo-trace` | buffer object 跟踪 |

GPU 参数数量多，完整清单见 `application/gpu/` 中的解析代码。

## Wi-Fi

| 参数 | 用途 |
| --- | --- |
| `yukino-wifi-probe=1` | 只读 SOC7 探针 |
| `yukino-wifi-off=1` | 关闭 Wi-Fi 路径 |
| `yukino-wifi-frontend-test=1` | 前端测试 |

## 触摸

| 参数 | 用途 |
| --- | --- |
| `yukino-touch-debug=1` | 触摸调试日志 |
| `nvt-force-poll=1` | 强制轮询 |
| `nvt-fw` / `nvt-fw-update` | 固件选择或更新 |
| `nvt-reset=1` | 复位控制器 |
| `nvt-10s=1` | 启动延迟 |
| `nvt-hw-spi` | 总线选择 |
| `nvt-display-reinit=1` | 显示重初始化 |
| `nvt-start-delay-ms` | 启动延迟毫秒 |

## USB 与 SCP

| 参数 | 用途 |
| --- | --- |
| `yukino-usb=...` | USB 控制路径 |
| `usb-mmio-posted=...` | MMIO posted 行为 |
| `disable-uart-irq=...` | 串口 IRQ 调试 |
| `scp-step=N` | SCP 启动阶段 |

## 使用原则

- 从最小参数集合开始，一次只增加一组。
- 记录完整命令行、镜像哈希和日志。
- 不要复制其他设备或旧会话的参数组合。
- 有副作用的参数只用于本地实验，不写入默认值。

## 相关页面

- [启动](/guide/booting)
- [调试](/guide/debugging)
- [命令](/reference/commands)
