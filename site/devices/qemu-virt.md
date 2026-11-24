---
title: QEMU virt
description: Yukino-XNU 在 QEMU virt 上的开发和启动链验证环境。
---

# QEMU virt

<div class="yx-device-head">
  <span class="yx-status host">宿主验证</span>
  <span class="yx-meta">qemu-virt · host-only</span>
</div>

QEMU virt 用于验证 LK2nd 入口、异常、帧缓冲和 XNU handoff 的通用路径。它不代表 Pearl 的硬件能力，也不能用来证明 iOS 用户态、GPU、Wi-Fi 或电源管理在真机上可用。

## 用途

- 在宿主上快速回归 LK2nd 入口和异常路径。
- 验证 simplefb、控制台和 XNU handoff 的合成 fixture。
- 在不接触真机的情况下检查构建和启动脚本。

## 构建

```sh
./build.sh --list
./build.sh qemu-virt release
```

基础 smoke：

```sh
python3 build/smoke.py out/qemu-virt/gnu/lk.bin
```

按构建输出调整镜像路径。可选的 fixture：

```sh
python3 build/smoke.py out/qemu-virt/gnu/lk.bin --debug --exception --smp
python3 build/smoke.py out/qemu-virt/gnu/lk.bin --framebuffer
```

## 边界

- 不包含 Pearl 的 UFS、触摸、GPU、Wi-Fi、电源或 USB 实现。
- 不启动真实 iOS 用户态。
- 不应把 QEMU 结果当作设备验证。

## 相关页面

- [构建](/guide/building)
- [LK2nd](/architecture/lk2nd)
- [启动链](/architecture/boot-chain)
