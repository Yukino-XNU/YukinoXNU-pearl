# Pearl HFSX 用户态重建

构建器从固定的 iPhone10,3 20H392 IPSW 读取 OS、SystemOS 和 AppOS。它保留原版 launchd 与服务缓存，部署 32 个系统应用，将 Cryptex 的 dyld 文件放到系统可发现的路径，然后生成 journaled、区分大小写的 HFSX。

`/private/etc/var.skel` 保存初始用户态种子，构建器同时将种子部署到同一卷的 `/private/var`。设备启动后可以持续保存设置。种子包括同版本迁移偏好和开发用 keybag。LaunchServices 和 MobileGestalt 在系统启动后生成各自的缓存。这个布局适配现有的 `iosroot` 分区。

Metal、metal2vulkan 和 PanVK 所需的 Pearl 运行库在打包时安装。构建器核对 Metal 插件和两份 GPU 动态库的 SHA-256，沿用 Pearl 的 Mali-G610 驱动和 1125×2562 @3× 逻辑画布。为兼容当前 CoreImage 桥，将原版 PortraitFilters 文件归档到 `PortraitFilters.cifilter.disabled`。

## 构建及验证

```sh
python3 build/bootstrap-ios-tools.py
python3 build/prepare-pearl-hfsx.py \
  --work out/pearl/hfsx-clean \
  --gpu-userspace out/pearl/gpu-userspace \
  --metal-bundle /path/to/NativeMaliMetal.bundle \
  --sparse
```

Metal 插件需要与 `--gpu-userspace` 中 `manifest.json` 的 `metal_vfs_bundle` 条目匹配。已有 APFS 导出可以通过 `--extracts` 复用。默认卷大小为 24 GiB，可用 `--size-mib` 调整。已有文件系统和构建回执时，可以用相同参数加 `--resume` 继续只读预检。使用 `--sparse` 时，构建器在刷机包展开校验通过后释放原始 HFSX 文件。需要同时保留两种格式时加 `--keep-raw`。

```sh
python3 build/xnu-linux.py kernel \
  --device-config devices/mediatek/xiaomi-pearl/device.mk \
  --out out/pearl/xnu/hfsx-clean --pearl-hfsx
```

从已知可用的 Pearl GPU 启动配置打包 boot v4。保留 `yukino-gpu-probe=9`、`mali-metal=1` 等现有 Mali 参数，使用 `yukino-hfsx-gpu=1`。启动时发现镜像中的 GPU 标记后，内核直接使用预装运行库。

验收先核对 `preflight.json`、HFSX 和 sparse 回执，再查看真机上的壁纸、相册或设置切换后的画面，以及 Mali 提交和成功翻页计数。90 Hz 模式与壁纸和 GPU 验收分别记录。

## 本轮真机结果

首版在挂载 HFSX 后直接加载了预装的 Metal/PanVK 运行库，通过 Mali 自检。移除额外的 launchd 禁用项并重启后，Pearl 进入 SpringBoard，90 Hz 配置下记录到 1320 次成功翻页、0 次拒绝。当前构建器沿用原版的启动服务配置。

桌面背景仍为黑色，「Add New Wallpaper」页面只有标题。新生成的 LaunchServices 数据库中未发现 CollectionsPoster、GradientPoster 或 LegacyPoster 的 bundle 标识。启动日志曾记录 PosterBoard 在初始化墙纸切换器时触发状态断言。单独处理该断言后，墙纸库仍为空白，试验补丁已撤下。

[xaga 用户态说明](https://github.com/lizi600jin/hakios-xaga/blob/2be3659f223594e8d2dd62f855bcdfe7a26aa436/README.md#ios-用户态) · [xaga 显示与壁纸记录](https://github.com/lizi600jin/hakios-xaga/blob/2be3659f223594e8d2dd62f855bcdfe7a26aa436/docs/DISPLAY.md)
