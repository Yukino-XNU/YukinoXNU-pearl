---
title: 变更记录
description: Yukino-XNU 文档站和公开状态的变更记录。
---

# 变更记录

本站只记录可公开的阶段状态。内部 session 笔记、设备日志原文和未验证结论不直接发布。

## 2026-12-14

### Pearl 硬件驱动与用户态进展

- **线性马达与 iOS 触感桥接**：新增 AW86927 线性马达内核驱动（`/dev/pearl-haptic`），在 ADT 发布 `/product/haptics` 与 `/buttons` 以显示 iOS 设置触感与铃声振动页面，并在 `PearlAudio.driver` 中新增 `VirtualAudioDevice_Actuator`（48 kHz 单声道）桥接设备（`mediaserverd` 已在真机完成注册，端到端铃声回放持续验证中）。
- **MT6895 MD1 基带**：修复 `FS_OPEN_DIR`（`0x0800`）与 `md_drdi_rf_set_idx = 3`，消除 `Z:\NVRAM\*` 目录枚举缺失；真机实测 `state=4 (READY)` 下 MIPC 会话握手、`AT+EGMR`、`AT+EMDVER?` 与 `0x050F` SIM1 卡槽检测均返回响应，并补充 `modem proto` / `modem sim-power` / `modem mipclog` 与二进制 EE 概览解析；新增 `AppleIPAppender` 最小桩消除 CommCenter `callStructMethod` 空指针崩溃（SIM1 就绪与射频入网仍在调试）。
- **快充与 I2C**：完善 MT6375 buck power-path 切换、SC8551 异步 `CHG_EN` 启动与故障位掩码，以及 MT6895 内核 I2C 传输稳定性。
- **启动命令行扩展**：将 XNU `boot_line` 缓冲区扩展至 1024 字节，避免长启动参数截断。
- 更新 [Redmi Note 12T Pro](/devices/pearl) 设备状态页。

## 2026-11-23

### 文档站

- 建立 `site/` VitePress 文档站。
- 增加 corot、Pearl、cannon、zircon 设备页，以及构建与启动、架构、参考和变更记录页面。
- 增加本地检查脚本 `npm run check`。
- 采用 Yukino-XNU 自己的雪主题，支持浅色、深色和跟随系统。
- 设备页手写 Markdown，不使用 UniXNU 的设备记录生成器。
- 首页只保留 hero 和三张 feature 卡片，移除下方长内容。

### 当前状态

- 设备列表覆盖 4 个联发科硬件目标：Xiaomi 13T Pro / Redmi K60 Ultra、Redmi Note 12T Pro、Redmi Note 9、Redmi Note 13 Pro+。
- Pearl 设备页记录 LK2nd、XNU 到 SpringBoard、CDC 控制台、HFSX 根卷和 GPU 部分路径。
- corot 记录设备配置和 XNU 设备源文件；cannon 记录早期 CPU/GIC/console；zircon 明确为编译期配置。
- Rothko 仓库为空，Cezanne 复用 corot 配置，不单独计设备。
- 壁纸、PosterBoard、Wi-Fi 和系统合成标注为调试中。
- 文档明确不发布 Apple 固件、IPSW、root 镜像、keybag、序列号、MAC 地址和校准数据。

## 2026-11

- 维护 LK2nd 启动菜单、显示、触摸、按键和 USB CDC 控制台。
- 维护 XNU 启动链，运行到 launchd 和 SpringBoard。
- 维护 HFSX 单根卷和持久数据路径。
- 继续 GPU / Metal、Wi-Fi、电源、音频和传感器 bring-up。
- 将设备事实和验证边界整理到 `site/`，逐步替代直接发布内部笔记。

## 记录规则

- 只添加已验证的功能或明确的调试状态。
- 每个状态附对应页面或证据边界。
- 不写“完整 iOS”“日常可用”等结论。
- 新增页面前先运行 `npm run check`，提交前运行 `npm run validate`。
