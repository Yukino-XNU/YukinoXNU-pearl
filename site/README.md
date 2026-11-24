# Yukino-XNU site

Yukino-XNU 的公开文档站。技术栈是 VitePress 1.6.4，不依赖 Python，也不使用 UniXNU 的 `board.toml` / `porting.toml` 生成流程。

## 本地运行

```sh
cd site
npm install
npm run dev
```

默认地址由 VitePress 打印。构建和预览：

```sh
npm run build
npm run preview
```

## 本地验证

```sh
npm run check
npm run validate
```

- `check`：检查 sidebar 与页面是否对应、站内链接、页面可达性、公开目录敏感文件、过度声明等本地规则。
- `build`：VitePress 构建，同时检查死链。
- `validate`：先运行 `check`，再运行 `build`。

## 目录

```text
site/
  package.json
  .vitepress/
    config.mts
    theme/
      index.ts
      custom.css
  public/
    logo.jpg
    logo-64.png
    logo-192.png
    robots.txt
  index.md
  devices/
  guide/
  architecture/
  reference/
  changelog.md
  en/
  scripts/check.mjs
```

## 内容规则

- 只写已经验证的行为。未验证的写“调试中”或“未实现”。
- 设备页手写 Markdown，不照搬 UniXNU 的记录生成流程。
- 每个操作步骤包含工作目录、命令、预期结果和下一步。
- 不发布 Apple 固件、IPSW、root 镜像、keybag、序列号、MAC 地址或校准数据。
- 首页不使用“完整 iOS”“日常可用”等结论。
- 新增页面后同步 `config.mts` 的 sidebar，并从相关页面链接到它。
- 改完运行 `npm run validate`。

## 部署

### GitHub Pages 项目页

```sh
YX_BASE=/YukinoXNU/ npm run build
```

产物在 `site/.vitepress/dist`。在 GitHub 仓库 Settings 里把 Pages 来源设为 GitHub Actions，并使用相同的 `YX_BASE`。

### GitHub Pages 自定义域名

```sh
npm run build
```

将 `site/public/CNAME` 设置为真实域名，保持 `base: '/'`，产物目录同上。

### Cloudflare Pages

- Build command: `cd site && npm ci && npm run build`
- Output directory: `site/.vitepress/dist`
- Node version: 22

## 图表依赖

当前页面使用 Markdown 文本图，不启用 Mermaid。这样本地构建只依赖 VitePress，避免 Mermaid 打包版本阻塞构建。需要图表时先确认可用的 Mermaid 版本，再加回 `mermaid` 与 `vitepress-plugin-mermaid`。

## 说明

`public/` 只放站点自身资源。不要把设备仓库的 `out/` 产物、日志压缩包或任何 Apple 二进制复制进来。日志与截图应放在可以公开的 release / CI artifact 中，并在页面内链接。
