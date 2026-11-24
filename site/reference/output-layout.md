---
title: 输出布局
description: 构建产物、候选镜像、日志和站点输出的目录约定。
---

# 输出布局

## 目录

```text
out/
  <codename>/
    candidates/
    payload/
    inputs/
    ...
  <product>/
  qemu-virt/
  tests/
site/
  .vitepress/
    dist/
```

`out/` 和 `site/.vitepress/dist/` 都是本地产物，不提交。

## 构建输出

典型文件：

| 文件 | 说明 |
| --- | --- |
| `lk.bin` | LK2nd 镜像 |
| `lk-boot-v4.img` | boot v4 打包结果 |
| `lk-boot-v4.json` | 包报告 |
| `kernel` | XNU Mach-O |
| `build.json` | XNU 构建元数据 |
| `xnu-payload.bin` | LK2nd 可加载的 XNU payload |

实际路径由 `--out`、产品名和 target 决定。不同设备仓库的目录名不同，先看 `./build.sh --list` 和构建日志，不要猜路径。

## 候选镜像

`out/<codename>/candidates/<candidate>/` 存放可回归的 boot 镜像、日志和报告。一个候选应至少包含：

- boot 镜像或 payload。
- 构建哈希。
- 启动日志。
- 截图或状态输出。
- 已知问题。

命名使用可读的候选名和时间戳，避免只写 `test1`、`final`。

## 输入

`out/<codename>/inputs/` 用于本地捕获的 boot header、`vendor_boot` 和 live FDT。这些文件：

- 不提交到 Git。
- 不上传到文档站。
- 不包含在公开 release 中。

## 日志

日志可以放在候选目录或单独归档：

- LK2nd 串口 / RAM log。
- XNU 控制台环。
- pstore / ramoops。
- CDC 截图和状态。

公开日志前删除设备序列号、MAC 地址、账号、用户文件和校准数据。

## 站点

```sh
cd site
npm run build
```

产物：

```text
site/.vitepress/dist/
```

部署时只发布这个目录。不要把 `site/node_modules/` 或缓存提交。

## 相关页面

- [构建](/guide/building)
- [调试](/guide/debugging)
- [命令](/reference/commands)
