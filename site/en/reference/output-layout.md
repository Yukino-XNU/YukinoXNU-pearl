---
title: Output layout
description: Directory conventions for build artifacts, candidate images, logs, and site output.
---

# Output layout

## Directories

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

`out/` and `site/.vitepress/dist/` are local artifacts and are not committed.

## Build output

Typical files:

| File | Description |
| --- | --- |
| `lk.bin` | LK2nd image |
| `lk-boot-v4.img` | boot v4 packaging result |
| `lk-boot-v4.json` | Package report |
| `kernel` | XNU Mach-O |
| `build.json` | XNU build metadata |
| `xnu-payload.bin` | XNU payload loadable by LK2nd |

The actual paths are determined by `--out`, the product name, and the target. Directory names differ between device repositories; check `./build.sh --list` and the build log first, and do not guess paths.

## Candidate images

`out/<codename>/candidates/<candidate>/` holds boot images, logs, and reports that can be used for regression. A candidate should contain at least:

- A boot image or payload.
- Build hashes.
- A boot log.
- A screenshot or status output.
- Known issues.

Use readable candidate names and timestamps; avoid names such as `test1` or `final`.

## Inputs

`out/<codename>/inputs/` is used for the locally captured boot header, `vendor_boot`, and live FDT. These files:

- Are not committed to Git.
- Are not uploaded to the documentation site.
- Are not included in public releases.

## Logs

Logs can be placed in a candidate directory or archived separately:

- LK2nd serial / RAM log.
- XNU console ring.
- pstore / ramoops.
- CDC screenshots and status.

Remove device serial numbers, MAC addresses, accounts, user files, and calibration data before publishing logs.

## Site

```sh
cd site
npm run build
```

Artifacts:

```text
site/.vitepress/dist/
```

Publish only this directory when deploying. Do not commit `site/node_modules/` or caches.

## Related pages

- [Building](/en/guide/building)
- [Debugging](/en/guide/debugging)
- [Commands](/en/reference/commands)
