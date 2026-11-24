# iOS 用户态 HFS 镜像一键构建器

这是一个**独立**的 iOS 用户态镜像构建工具，不依赖、也不修改任何内核工程。它只做一件事：

```text
Apple IPSW
  -> 提取 OS / SystemOS / AppOS / DeviceTree
  -> 只读挂载 APFS DMG
  -> 合并成用户态目录树
  -> 生成可启动的日志式 HFSX 镜像
  -> 可选转换为 Android sparse 镜像
```

默认输出：

```text
out/userland-20H392-desktop.hfs
out/userland-20H392-desktop.rawsparse.img
out/userland-20H392-desktop.json
```

> 本工具不包含 Apple 二进制文件。首次构建需要你提供匹配的 IPSW，或让它从 Apple CDN 下载。
> 生成的镜像包含 Apple 用户态文件，请自行确认授权和使用范围。

---

## 1. 环境要求

### 推荐系统

- 64 位 Linux（x86_64）
- Debian 12、Ubuntu 22.04 / 24.04
- 不建议在 macOS / Windows 上直接运行；APFS 读取依赖 Linux FUSE

### 必需软件

Debian / Ubuntu：

```bash
sudo apt-get update
sudo apt-get install -y \
  build-essential cmake pkg-config \
  libfuse3-dev zlib1g-dev libbz2-dev \
  python3 python3-venv \
  curl ca-certificates \
  hfsprogs
```

其中：

| 软件 | 用途 |
|---|---|
| Python 3.10+ | 构建脚本 |
| C / C++ 编译器、CMake、Make | 编译 APFS / HFS 工具 |
| `libfuse3-dev`、`fuse3` | 只读挂载 APFS DMG |
| `zlib1g-dev`、`libbz2-dev` | APFS / HFS 解压支持 |
| `hfsprogs` | `mkfs.hfsplus`、`fsck.hfsplus` |
| `curl` | 下载 IPSW（如果使用 `--ipsw` 可不用） |
| `dpkg-deb` | `hfsprogs` 缺失时解包固定版本 |

如果系统没有 `hfsprogs`，脚本会自动下载固定版本的 `hfsprogs` 包到 `.tools/`，不需要 root。

### 权限与 FUSE

普通用户构建即可，不需要 root，也不会写手机或块设备。

需要：

```bash
ls -l /dev/fuse
```

当前用户必须能通过 `fusermount3` 挂载 FUSE。桌面 Linux 通常已经满足；容器/服务器环境需要额外授予 `/dev/fuse`。

### 磁盘和内存

建议至少：

- 空闲磁盘：**50 GiB**
- 内存：**8 GiB** 以上

大致占用：

```text
IPSW                 约 6 GiB
解压后的 DMG          约 7 GiB
原始 HFS 镜像         约 19 GiB
Android sparse 镜像   约 15 GiB
```

如果只要 HFS，可使用 `--format hfs` 省掉 sparse 镜像。

### 网络

- 使用默认配置时需要访问 Apple CDN 下载 IPSW。
- 工具源码已经随包放在 `vendor/`，编译不需要联网。
- 如果使用 `--ipsw /path/to/file.ipsw`，构建本身可以完全离线。

---

## 2. 快速开始

```bash
cd ios-userland-hfs

# 检查环境
./build.sh --check

# 一键构建（首次会编译工具、下载/解压 IPSW、生成镜像）
./build.sh
```

默认使用 `config/source.json` 中固定的固件：

```text
iPhone10,3 / iPhone10,6
iOS 16.7.16 (20H392)
board: d22ap
```

如果 IPSW 已经在本机：

```bash
./build.sh --ipsw /path/to/iPhone10,3,iPhone10,6_16.7.16_20H392_Restore.ipsw
```

只生成 HFS，不生成 sparse：

```bash
./build.sh --ipsw /path/to/restore.ipsw --format hfs
```

只验证输入和目录计划，不写 19 GiB 镜像：

```bash
./build.sh --plan-only
```

只编译工具：

```bash
./build.sh --bootstrap-only
```

如果 HFS 已经生成，只想重新转换 sparse：

```bash
./build.sh --reuse-hfs --format both
```

不依赖 IPSW 的小镜像自测：

```bash
./tests/smoke.sh
```

---

## 3. 构建档位

```bash
--profile desktop   # 默认：进入桌面用的开发状态（SetupDone 等）
--profile gui       # 只准备 GUI/恢复目录，不写桌面完成状态
--profile clean     # 最干净的合并用户态，不加 GUI/桌面状态
```

推荐：

- 想直接看到桌面：`desktop`
- 想自己走设置向导：`gui` 或 `clean`
- 做最小验证：`clean`

`desktop` 会写入开发用的 Setup 完成偏好，并禁用部分虚拟音频插件；这不是生产激活方案，也不会伪造激活证书或 SEP 状态。

---

## 4. 输出与转换

### 4.1 原始 HFSX

```text
out/userland-<build>-<profile>.hfs
```

格式：

- HFSX（大小写敏感）
- 日志式 HFS+
- 卷名：`iOSRoot`
- 已通过 `fsck.hfsplus -q`

同时生成：

```text
out/userland-<build>-<profile>.json
```

记录固件信息、profile、镜像大小和 SHA-256。

### 4.2 Android sparse

```text
out/userland-<build>-<profile>.rawsparse.img
```

由 `src/sparse.py` 生成，不依赖 Android SDK 的 `img2simg`。格式为 Android sparse v1，可直接交给 `fastboot` / `simg2img`。

选择输出：

```bash
--format hfs      # 只生成 .hfs
--format sparse   # 生成 .hfs + .rawsparse.img
--format both     # 默认，等价于 sparse
```

### 4.3 转换流程

```text
IPSW
  └─ zip 解压 Selected BuildIdentity
       ├─ OS.dmg
       ├─ SystemOS.dmg
       ├─ AppOS.dmg
       └─ DeviceTree.im4p

OS / SystemOS / AppOS
  └─ apfs-fuse -o ro 只读挂载
       └─ 合并 root 树、Cryptex 别名、固件子树

合并后的目录树
  └─ mkfs.hfsplus -s -J 8M
       └─ hfs-image 写入 catalog / data fork
            └─ fsck 修复 + quick check
                 └─ .hfs

.hfs
  └─ sparse.py（4 KiB 块，零块用 DONT_CARE）
       └─ .rawsparse.img
```

---

## 5. 目录结构

```text
ios-userland-hfs/
├── build.sh                 # 一键入口
├── config/
│   ├── source.json          # 固件 pin（产品、版本、URL、SHA-256）
│   ├── hfsprogs.json        # hfsprogs 固定包（缺失时使用）
│   └── vendor-pins.json     # 第三方源码固定版本
├── src/
│   ├── build.py             # 总流程
│   ├── bootstrap_tools.py   # 编译 APFS/HFS 工具
│   ├── fetch_ipsw.py        # 下载/校验/解压 IPSW
│   ├── prepare_root.py      # 合并用户态并生成 HFS
│   ├── hfsimage.py          # HFSX 写入
│   ├── check_image.py       # 只读镜像检查
│   ├── sparse.py            # Android sparse 转换
│   ├── identity.py          # BuildManifest / DeviceTree 校验
│   ├── hfs-image.c          # 通过 libdmg-hfsplus 写入 HFS
│   └── hfs-read.c           # 只读检查工具
├── vendor/
│   ├── apfs-fuse/           # 固定源码
│   └── libdmg-hfsplus/      # 固定源码（已打补丁）
├── patches/                 # HFS 源码补丁（留档）
├── tests/smoke.sh           # 不依赖 IPSW 的小镜像测试
├── .tools/                  # 构建生成，可删除
├── work/                    # 解压、挂载、计划，可删除
└── out/                     # 最终镜像
```

`.tools/`、`work/`、`out/` 都已加入 `.gitignore`。

---

## 6. 自定义固件

编辑 `config/source.json`：

```json
{
  "product": "iPhone10,3",
  "version": "16.7.16",
  "build": "20H392",
  "board": "d22ap",
  "filename": "iPhone10,3,iPhone10,6_16.7.16_20H392_Restore.ipsw",
  "url": "https://...",
  "size": 6171035648,
  "sha256": "...",
  "sha1": "..."
}
```

要求：

1. `product` 必须出现在 `BuildManifest.plist` 的 `SupportedProductTypes`；
2. `board` 必须匹配一个 `BuildIdentity.Info.DeviceClass`（例如 `d22ap`）；
3. `build` / `version` 必须与 `BuildManifest.plist` 完全一致；
4. 选中的 BuildIdentity 必须包含：
   - `OS`
   - `Cryptex1,SystemOS`
   - `Cryptex1,AppOS`
   - `DeviceTree`
5. `--ipsw` 指定已有文件时，大小和 SHA-256 仍会按 pin 校验。

不同 iOS 版本的 Cryptex / BuildIdentity 结构可能不同；本工具只按上述键选择，未做跨版本兼容层。

---

## 7. 校验

构建完成后会自动运行：

- `fsck.hfsplus -f -y`：修复新镜像的卷头小问题
- `fsck.hfsplus -q`：快速确认文件系统干净
- `check_image.py`：
  - HFSX + journaled 标志
  - `/System/Library/CoreServices/SystemVersion.plist` 与固件 pin 一致
  - `/sbin/launchd`、`/usr/lib/dyld` 为原生 ARM64
  - dyld shared cache 主文件及子缓存存在
  - `/private/var/keybags/systembag.kb` 为无加密开发占位
  - `/private/preboot/<BuildManifest SHA-384>/usr/standalone/firmware`
  - `gui` / `desktop` 档位的迁移与 Setup 状态

检查是只读的，不会修改镜像。

单独运行：

```bash
python3 src/check_image.py out/userland-20H392-desktop.hfs \
  --gui --migration-ready --desktop
```

---

## 8. 已知限制

- **不构建内核**：本工具只生成用户态 HFS 镜像。
- **不处理激活 / SEP / 基带 / 个性化**：`systembag.kb` 是无密钥占位，仅用于开发环境。
- **不复制扩展属性和文件标志**：HFS 写入器会展开硬链接，当前不写入 xattr / flags。
- **desktop/gui 档位是开发辅助**：会写入 Setup 完成偏好，不是生产部署方案。
- **Apple 二进制未修改**：所有 Apple 文件按原样复制；本工具只做文件系统转换。
- **不保证跨设备启动**：镜像只包含与所选 IPSW 对应的用户态。
- **sparse 输出未签名**：镜像不是 Apple 签名产物；刷写前请确认目标设备与分区布局。

---

## 9. 常见问题

### `apfs-fuse: failed to mount`

```bash
ls -l /dev/fuse
fusermount3 --version
```

确认当前用户有 FUSE 权限。容器中需要 `--device /dev/fuse` 和适当的 `--cap-add SYS_ADMIN`。

### `mkfs.hfsplus: command not found`

安装：

```bash
sudo apt-get install -y hfsprogs
```

或者直接重新运行；脚本会尝试下载 `config/hfsprogs.json` 中的固定包。

### `disk full` / 磁盘不足

先只生成 HFS：

```bash
./build.sh --format hfs
```

然后清理 `work/` 或旧的 `out/` 镜像。构建过程不会覆盖已有镜像。

### `hfs-image: error reading`

这是从 FUSE 读取源文件时的瞬时错误。重新运行构建即可；已完成的解压和工具编译会被复用。HFS 阶段的中间文件会重新生成。

### 我想完全离线

准备：

- 一个匹配 `config/source.json` 的 IPSW
- 已安装 `hfsprogs`（或允许脚本使用已缓存的 `.tools/`）

然后：

```bash
./build.sh --ipsw /path/to/restore.ipsw --format hfs
```

`vendor/` 已包含工具源码，不需要再访问 GitHub。

---

## 10. 许可与来源

- `vendor/apfs-fuse`：见其 `LICENSE`
- `vendor/libdmg-hfsplus`：见其 `LICENSE`
- `src/hfs-image.c`、`src/hfs-read.c`：GPL-3.0-or-later
- 本工具不包含 Apple IPSW 或 Apple 二进制文件

详见 `THIRD_PARTY_NOTICES.md`。
