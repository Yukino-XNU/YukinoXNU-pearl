---
title: Changelog
description: Changelog for the Yukino-XNU documentation site and public status.
---

# Changelog

This site records only stage status that can be made public. Internal session notes, raw device logs and unverified conclusions are not published directly.

## 2026-11-23

### Documentation site

- Created the `site/` VitePress documentation site.
- Added device pages for corot, Pearl, cannon and zircon, plus build and boot, architecture, driver, reference and changelog pages.
- Added the local check script `npm run check`.
- Adopted Yukino-XNU's own snow theme, with light, dark and follow-system modes.
- Device pages are handwritten Markdown and do not use the UniXNU device record generator.
- The home page keeps only the hero and three feature cards; the long content below was removed.

### Current status

- The device list covers 4 MediaTek hardware targets: Xiaomi 13T Pro / Redmi K60 Ultra, Redmi Note 12T Pro, Redmi Note 9 and Redmi Note 13 Pro+.
- The Pearl device page records LK2nd, XNU through to SpringBoard, the CDC console, the HFSX root volume and partial GPU paths.
- corot records the device configuration and XNU device source files; cannon records early CPU/GIC/console; zircon is explicitly a compile-time configuration.
- The Rothko repository is empty; Cezanne reuses the corot configuration and is not counted as a separate device.
- Wallpaper, PosterBoard, Wi-Fi and system compositing are marked as in progress.
- The documentation explicitly does not publish Apple firmware, IPSW, root images, keybags, serial numbers, MAC addresses or calibration data.

## 2026-11

- Maintain the LK2nd boot menu, display, touch, buttons and USB CDC console.
- Maintain the XNU boot chain, running up to launchd and SpringBoard.
- Maintain the HFSX single root volume and persistent data paths.
- Continue GPU / Metal, Wi-Fi, power, audio and sensor bring-up.
- Organize device facts and verification boundaries in `site/`, gradually replacing direct publication of internal notes.

## Recording rules

- Add only verified features or explicit debugging status.
- Attach a corresponding page or evidence boundary to each status.
- Do not write conclusions such as "complete iOS" or "ready for daily use".
- Run `npm run check` before adding pages, and `npm run validate` before committing.
