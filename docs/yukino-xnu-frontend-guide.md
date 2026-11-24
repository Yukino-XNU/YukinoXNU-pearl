# Yukino-XNU 前端 / 文档站指南

> 项目：**Yukino-XNU**（`Yukino-XNU/YukinoXNU`，Pearl 设备仓库 `Yukino-XNU/YukinoXNU-pearl`）  
> 目标：给 Yukino-XNU 做一个类似 unixnu.com 的文档/展示前端，但内容模型、品牌和部署都归 Yukino-XNU 自己。  
> 结论：**用 VitePress 在仓库里建一个 `site/`，设备页手写 Markdown 或由简单的 `devices.json` 生成；不要照搬 UniXNU 的 `board.toml` / `porting.toml` / `sync-devices.yml`。**

---

## 0. 先明确：Yukino-XNU 不是 UniXNU

| 项目 | 内容模型 | 前端做法 |
| --- | --- | --- |
| UniXNU | `board.toml` + `porting.toml`，catalog workflow 自动生成设备页 | 不适合直接照搬 |
| **Yukino-XNU** | `specs/` 内部记录 + `application/` 源码 + `devices/` 设备目录 | 自己维护 `site/`，设备页手写或用简单数据文件生成 |

Yukino-XNU 目前没有公开文档站，也没有 `board.toml`/`porting.toml`。  
所以前端应该是：

```text
site/
  package.json
  .vitepress/
    config.mts
    theme/
      index.ts
      custom.css
  index.md
  devices/
    index.md
    pearl.md
    qemu-virt.md
  guide/
    building.md
    booting.md
    flashing.md
    debugging.md
  architecture/
    boot-chain.md
    lk.md
    xnu.md
    memory.md
  drivers/
    display.md
    gpu.md
    usb.md
    wifi.md
    touch.md
    storage.md
  reference/
    boot-arguments.md
    commands.md
    output-layout.md
  changelog.md
```

---

## 1. 技术栈

和 unixnu.com 一样用 VitePress，但依赖和配置由 Yukino-XNU 自己维护：

```json
{
  "name": "yukino-xnu-site",
  "private": true,
  "type": "module",
  "scripts": {
    "dev": "vitepress dev",
    "build": "vitepress build",
    "preview": "vitepress preview"
  },
  "devDependencies": {
    "mermaid": "^11.17.2",
    "vitepress": "1.6.4",
    "vitepress-plugin-mermaid": "^2.0.17"
  }
}
```

要求：

- Node.js 22+
- npm 10+
- 不需要 Python（Yukino-XNU 没有 UniXNU 的 record generator）

本地运行：

```sh
cd site
npm install
npm run dev
```

构建：

```sh
npm run build
npm run preview
```

产物在 `site/.vitepress/dist`。

---

## 2. 站点配置

`site/.vitepress/config.mts`：

```ts
import { defineConfig } from 'vitepress'
import { withMermaid } from 'vitepress-plugin-mermaid'

export default withMermaid(defineConfig({
  lang: 'zh-CN',
  title: 'Yukino-XNU',
  description: '在非 Apple ARM64 设备上运行 iOS 用户态的实验性 bring-up。',
  cleanUrls: true,
  lastUpdated: true,
  head: [
    ['link', { rel: 'icon', type: 'image/svg+xml', href: '/logo.svg' }],
    ['meta', { name: 'theme-color', content: '#0b1020' }],
  ],
  themeConfig: {
    logo: '/logo.svg',
    siteTitle: 'Yukino-XNU',
    nav: [
      { text: '设备', link: '/devices/' },
      { text: '构建与启动', link: '/guide/building' },
      { text: '架构', link: '/architecture/boot-chain' },
      { text: '驱动', link: '/drivers/display' },
      { text: '参考', link: '/reference/boot-arguments' },
    ],
    sidebar: {
      '/devices/': [
        {
          text: '设备',
          items: [
            { text: '设备列表', link: '/devices/' },
            { text: 'Redmi Note 12T Pro (Pearl)', link: '/devices/pearl' },
            { text: 'QEMU virt', link: '/devices/qemu-virt' },
          ],
        },
      ],
      '/guide/': [
        {
          text: '构建与启动',
          items: [
            { text: '构建', link: '/guide/building' },
            { text: '启动', link: '/guide/booting' },
            { text: '刷机', link: '/guide/flashing' },
            { text: '调试', link: '/guide/debugging' },
          ],
        },
      ],
      '/architecture/': [
        {
          text: '架构',
          items: [
            { text: '启动链', link: '/architecture/boot-chain' },
            { text: 'LK', link: '/architecture/lk' },
            { text: 'XNU', link: '/architecture/xnu' },
            { text: '内存', link: '/architecture/memory' },
          ],
        },
      ],
      '/drivers/': [
        {
          text: '驱动',
          items: [
            { text: '显示', link: '/drivers/display' },
            { text: 'GPU', link: '/drivers/gpu' },
            { text: 'USB', link: '/drivers/usb' },
            { text: 'Wi-Fi', link: '/drivers/wifi' },
            { text: '触摸', link: '/drivers/touch' },
            { text: '存储', link: '/drivers/storage' },
          ],
        },
      ],
      '/reference/': [
        {
          text: '参考',
          items: [
            { text: '启动参数', link: '/reference/boot-arguments' },
            { text: '命令', link: '/reference/commands' },
            { text: '输出布局', link: '/reference/output-layout' },
          ],
        },
      ],
    },
    search: { provider: 'local' },
    socialLinks: [
      { icon: 'github', link: 'https://github.com/Yukino-XNU/YukinoXNU' },
    ],
    editLink: {
      pattern: 'https://github.com/Yukino-XNU/YukinoXNU/edit/main/site/:path',
      text: '在 GitHub 上编辑此页',
    },
    footer: {
      message: '实验性项目，不提供任何 Apple 固件或 IPSW。',
      copyright: 'Copyright 2026 Yukino-XNU contributors',
    },
    outline: { level: [2, 3], label: '本页内容' },
  },
}))
```

如果部署到 GitHub Pages 项目页（`https://<user>.github.io/YukinoXNU/`），加：

```ts
base: '/YukinoXNU/',
```

如果部署到自定义域名（例如 `yukinoxnu.com`），保持 `base: '/'`。

---

## 3. 主题与品牌

`site/.vitepress/theme/index.ts`：

```ts
import DefaultTheme from 'vitepress/theme'
import './custom.css'

export default {
  extends: DefaultTheme,
}
```

`site/.vitepress/theme/custom.css`：

```css
:root {
  --vp-c-brand-1: #6ea8ff;
  --vp-c-brand-2: #4b86e8;
  --vp-c-brand-3: #2f66c4;
  --vp-c-bg: #0b1020;
  --vp-c-bg-alt: #10172b;
  --vp-c-text-1: #e8eefc;
}

.VPHero .name {
  background: linear-gradient(120deg, #9cc4ff, #6ea8ff 45%, #b48cff);
  -webkit-background-clip: text;
  background-clip: text;
}
```

品牌建议：

- 主色：冰蓝 / 深蓝 / 紫，呼应 “Yukino”（雪）。
- Logo：自己画一个简单的雪花/终端提示符 SVG，不要使用 Apple 商标。
- 首页标语直接写当前状态，例如：

```text
Yukino-XNU
在 MediaTek 设备上运行 iOS 用户态的实验性 bring-up。
```

不要写“完整 iOS”“日常可用”之类未验证的结论。

---

## 4. 首页

`site/index.md`：

```md
---
layout: home

hero:
  name: Yukino-XNU
  text: iOS userland on non-Apple ARM64
  tagline: LK + XNU bring-up for MediaTek devices. Experimental, evidence-first.
  actions:
    - theme: brand
      text: 设备
      link: /devices/
    - theme: alt
      text: 构建与启动
      link: /guide/building
    - theme: alt
      text: GitHub
      link: https://github.com/Yukino-XNU/YukinoXNU

features:
  - title: 自建 LK
    details: 从零实现启动菜单、显示、触摸、USB CDC 控制台和 XNU handoff。
  - title: 原生 XNU
    details: 在 MediaTek MT6895 上启动 XNU，运行 iOS 16.7.16 用户态。
  - title: 证据优先
    details: 每个结论都对应串口日志、CDC 截图、构建哈希或可复现命令。
---
```

首页下方可以加一个“当前状态”表格：

```md
## 当前状态

| 子系统 | 状态 |
| --- | --- |
| 启动链 | 已验证 |
| 显示 / 触摸 | 已验证 |
| USB CDC 控制台 | 已验证 |
| GPU / Metal | 部分验证 |
| 壁纸 / PosterBoard | 调试中 |
| Wi-Fi | 调试中 |
```

状态只写 `已验证` / `宿主验证` / `调试中` / `未实现`，不要写模糊的“基本可用”。

---

## 5. 设备页模板

Yukino-XNU 不需要 UniXNU 的 `porting.toml`。每个设备一个 Markdown 页即可：

`site/devices/pearl.md`：

```md
# Redmi Note 12T Pro (Pearl)

| 项 | 值 |
| --- | --- |
| 设备 | Redmi Note 12T Pro |
| 代号 | pearl |
| SoC | MediaTek MT6895 |
| 型号 | 23054RA19C |
| iOS | 16.7.16 (20H392) |
| 设备类 | d22ap / iPhone15,3 |
| 状态 | 实验性 bring-up |

## 当前可用

- LK 启动菜单、显示、触摸、按键
- XNU 启动到 SpringBoard
- USB CDC 控制台 / 截图 / 文件读取
- HFSX 264G 单根卷
- GPU / Metal 部分渲染

## 当前问题

- 壁纸选择为 `none`，PosterBoard 尚未渲染默认壁纸
- WidgetRenderer 扩展显示 `Waiting...`
- 帧率 / commit-to-complete 仍有优化空间

## 硬件

| 模块 | 信息 |
| --- | --- |
| 显示 | 1080×2460，DSI |
| 触摸 | Novatek |
| 存储 | UFS |
| GPU | Mali |
| USB | MTU3 |

## 启动链

```text
LK -> XNU -> launchd -> SpringBoard
```

## 构建

```sh
# 具体命令以仓库当前脚本为准
python3 build/xnu-linux.py kernel --device-config devices/mediatek/xiaomi-pearl/device.mk
```

## 证据

- 串口日志：`out/pearl/...`
- CDC 截图：`/tmp/opencode/wallpaper/...`
- 构建哈希：`out/pearl/payload/...json`

> 证据链接只放可公开的日志/截图/哈希；不要放 Apple 固件、IPSW、keybag、序列号、MAC、校准数据。
```

`site/devices/index.md`：

```md
# 设备

| 设备 | 代号 | SoC | 状态 |
| --- | --- | --- | --- |
| [Redmi Note 12T Pro](/devices/pearl) | pearl | MT6895 | 实验性 |
| [QEMU virt](/devices/qemu-virt) | qemu-virt | virt | 开发/验证 |
```

如果设备多了，再加一个 `site/.vitepress/devices.json` 和一个小脚本生成索引；一开始不需要。

---

## 6. 内容结构建议

把 `specs/` 里的内部记录整理成稳定的公开页面，而不是直接发布 session 笔记：

| 站点目录 | 内容来源 |
| --- | --- |
| `architecture/boot-chain.md` | `application/main.c`、`application/xnu/`、`specs/session-*` |
| `architecture/lk.md` | `application/`（memu、simplefb、cpu、gic、ufs、usb） |
| `architecture/xnu.md` | `devices/mediatek/xiaomi-pearl/xnu/`、patch series |
| `drivers/display.md` | `application/display/`、`application/simplefb/` |
| `drivers/gpu.md` | `application/gpu/`、`build/pearl-metal/` |
| `drivers/usb.md` | `devices/.../pearl_usb.c`、`xnu_cdc_control.c` |
| `drivers/wifi.md` | `devices/.../xnu_wifi_live.c`、`application/wifi/` |
| `drivers/touch.md` | `devices/.../xnu_touch.c`、`application/touch/` |
| `drivers/storage.md` | `application/ufs/`、`build/mk-hfs-root.py`、HFS 工具 |
| `guide/building.md` | `build/build.sh`、`build/xnu-linux.py`、`device.mk` |
| `guide/booting.md` | `build/pack-boot-v4.py`、`prepare-gpu-*.py` |
| `guide/debugging.md` | `build/pearl-cdc-control.py`、串口日志、ramoops |
| `reference/boot-arguments.md` | `PE_parse_boot_argn(...)` 的实际参数 |
| `reference/commands.md` | 构建、刷机、CDC、日志命令 |

写作原则：

- 只写已经验证的行为；未验证的写“调试中/未实现”。
- 每个 procedure 给输入、工作目录、命令、预期结果、下一步。
- 不把内部 session 笔记原样搬上去；先提炼成稳定页面。
- 设备专属值放设备页，通用流程放 `guide/` 或 `drivers/`。
- 不发布 Apple 二进制、IPSW、root 镜像、keybag、序列号、MAC、校准数据。

---

## 7. 新增页面

1. 创建 `site/<section>/<page>.md`。
2. 在 `config.mts` 的 `sidebar` 里加对应条目。
3. 从相关 index 或上一级页面链接到它。
4. 跑 `npm run build`，修死链。

如果要做中英双语：

- `site/` 作为中文根；
- `site/en/` 作为英文；
- `config.mts` 加 `locales`；
- 两边 sidebar/nav 都要有。

建议先做中文，等内容稳定后再加英文，避免维护两份未定稿。

---

## 8. 部署

### GitHub Pages

- 仓库 Settings → Pages → Source: GitHub Actions。
- 构建命令：

```sh
cd site
npm ci
npm run build
```

- 产物：`site/.vitepress/dist`。
- 项目页需要 `base: '/YukinoXNU/'`。
- 自定义域名：`site/public/CNAME` 写 `yukinoxnu.com`，`base: '/'`。

### Cloudflare Pages

- Build command: `cd site && npm ci && npm run build`
- Output directory: `site/.vitepress/dist`
- Node 版本选 22。

### 本地预览

```sh
cd site
npm run dev
```

---

## 9. 提交前检查

- [ ] `npm run build` 通过
- [ ] 没有站内死链
- [ ] 新页面已加 sidebar
- [ ] 设备页状态与真实日志一致
- [ ] 没有 Apple 固件 / IPSW / root 镜像 / keybag / 序列号 / MAC / 校准数据
- [ ] 没有把内部 session 笔记原样发布
- [ ] 首页没有“完整 iOS / 日常可用”等过度声明
- [ ] 如果用了自定义域名，`CNAME` 和 `base` 一致

---

## 10. 一句话总结

Yukino-XNU 的前端就是 **`site/` 下的 VitePress 文档站**：

- 首页 + 设备页 + 构建/启动 + 架构 + 驱动 + 参考；
- 设备页手写 Markdown，不照搬 UniXNU 的 `porting.toml`；
- 品牌用 Yukino-XNU 自己的名字、颜色和 logo；
- `npm run build` 出静态站，部署到 GitHub Pages / Cloudflare Pages。

如果后面设备数量多了，再考虑加 `devices.json` + 生成脚本；现在保持简单。
