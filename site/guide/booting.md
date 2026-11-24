---
title: 启动
description: 从 boot v4 到 LK2nd、XNU 和 SpringBoard 的启动流程与预期结果。
---

# 启动

<div class="yx-device-head">
  <span class="yx-status verified">Pearl 已验证</span>
  <span class="yx-meta">其他设备阶段见设备页</span>
</div>

## 启动顺序

```text
Android boot v4
  -> LK2nd
  -> LK2nd 菜单
  -> XNU payload
  -> launchd
  -> SpringBoard
```

LK2nd 负责早期显示、触摸、按键、菜单和 handoff。Pearl 当前从 `iosroot` 加载用户态，并由 launchd 启动 SpringBoard。其他设备可能还停留在早期 LK2nd 或 XNU 阶段。

更完整的分层说明见 [启动链](/architecture/boot-chain)。

## LK2nd 菜单

当前菜单行为以设备实测为准，Pearl 的状态是：

- 默认选择 Android，保留 10 秒倒计时。
- 手动选择 iOS 后启动 XNU。
- 高级选项由当前 LK2nd 实现决定。
- 未选择时按倒计时进入默认项。

菜单和按键路径见 [LK2nd](/architecture/lk2nd)。

## 准备 payload

```sh
python3 build/pack-xnu.py \
  --kernel out/<product>/xnu/linux/kernel \
  --command-line "-v serial=1" \
  --output out/<codename>/payload/xnu-payload.bin
```

参数不要直接照抄。先用最小集合确认启动，再按 [启动参数](/reference/boot-arguments) 增加调试项。

## 打包 boot v4

```sh
./build.sh <product> debug \
  --xnu-bootstrap \
  --xnu-bundle out/<codename>/payload/xnu-payload.bin \
  --target boot-v4 \
  --boot-header out/<codename>/inputs/boot_a.img \
  --vendor-boot out/<codename>/inputs/stock-vendor_boot.img \
  --fdt out/<codename>/inputs/live.dtb
```

确认输出镜像和报告：

```sh
find out -name lk-boot-v4.img -maxdepth 4
find out -name lk-boot-v4.json -maxdepth 4
```

路径以实际构建输出为准。

## 刷入并启动

完整刷机步骤见 [刷机](/guide/flashing)。最低检查：

```sh
fastboot devices
fastboot getvar current-slot
fastboot getvar partition-size:boot_a
```

写入当前 slot 对应分区后重启。Pearl 实测的 fastboot 路径不支持临时启动，必须写入 boot 分区再重启。其他设备以各自 fastboot 行为为准。

## 预期结果

Pearl 启动成功时：

- LK2nd 菜单出现，触摸和按键可用。
- 选择 iOS 后进入 XNU。
- XNU 挂载根卷并启动 launchd。
- SpringBoard 出现。

出现问题时：

- LK2nd 阶段：读取串口日志或 LK2nd RAM log。
- XNU 阶段：读取 pstore / ramoops 或 `iosroot` 末尾的 XNU 控制台环。
- 用户态阶段：使用 CDC 控制台读取状态和截图。

具体命令见 [调试](/guide/debugging)。

::: warning 不要据此判断稳定性
能进入 SpringBoard 不代表 GPU、Wi-Fi、壁纸或系统合成已经稳定。其他设备也不自动继承 Pearl 的结果。设备页只按证据标注状态。
:::

## 相关页面

- [构建](/guide/building)
- [刷机](/guide/flashing)
- [XNU](/architecture/xnu)
- [输出布局](/reference/output-layout)
