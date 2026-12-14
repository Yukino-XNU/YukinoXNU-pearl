---
title: Redmi Note 12T Pro
description: Pearl hardware, currently working features, known issues and build entry points.
---

# Redmi Note 12T Pro

<div class="yx-device-head">
  <span class="yx-status wip">Experimental bring-up</span>
  <span class="yx-meta">iOS 16.7.16 (20H392) · d22ap</span>
</div>

Pearl is currently the most feature-complete validation device. This page corresponds to the Redmi Note 12T Pro.

| Item | Value |
| --- | --- |
| Device | Redmi Note 12T Pro |
| Codename | `pearl` |
| Model | 23054RA19C |
| SoC | MediaTek MT6895 |
| CPU | 4× Cortex-A78 + 4× Cortex-A55 |
| GPU | Mali-G610 |
| iOS | 16.7.16 (20H392) |
| Device class | `d22ap` / `iPhone15,3` |
| Status | Experimental bring-up |

## Currently working

- LK2nd boot menu, display, touch and buttons.
- XNU boots to SpringBoard (with 120 Hz display refresh, 3-cluster CPU and Mali-G610 DVFS).
- USB CDC console, status reads, screenshots and file reads.
- HFSX / APFS persistent data volume (`YukinoStore`) works.
- GPU / Metal rendering paths.
- MT6375 USB-PD 3.0 PPS and SC8551 2:1 charge pump fast-charging closed-loop path.
- Audio output (TFA9873 speaker + `PearlAudio.driver`) and AW86927 LRA hardware driver (`/dev/pearl-haptic`, iOS Haptics Settings page and `VirtualAudioDevice_Actuator` registered).
- MT6637 Bluetooth HCI bridge and firmware staging path.

::: warning Status boundaries
"Currently working" means the feature paths run; it does not mean the system is suitable for daily use. Wi-Fi networking, baseband SIM1/RF registration, end-to-end iOS ringtone haptic playback and CommCenter runtime are still being debugged.
:::

## Current issues

- Wallpaper selection is `none`; PosterBoard does not yet render a default wallpaper.
- The WidgetRenderer extension shows `Waiting...`.
- The Wi-Fi N9 / WFDMA runtime is still being debugged; networking is not claimed to work.
- MT6895 MD1 baseband boots to `READY (state=4)` with `FS_OPEN_DIR` / `drdi=3`, RPC and MIPC handshake working (`AT+EGMR` / `AT+EMDVER?` / `0x050F` card detect responding), while SIM1 initialization (`+ESIMS: 255`), RF registration and CommCenter remain in progress.
- AW86927 LRA hardware drive and `VirtualAudioDevice_Actuator` HAL registration work, while end-to-end iOS ringtone/system haptic playback is still being validated.

## Hardware

| Module | Details | Status |
| --- | --- | --- |
| Display | 1080×2460, DSI, 407 DPI, 120 Hz | <span class="yx-status verified">Verified</span> |
| Touch | Novatek NVT, firmware download and coordinate mapping | <span class="yx-status verified">Verified</span> |
| Storage | UFS, `iosroot` root volume and `YukinoStore` data volume | <span class="yx-status verified">Verified</span> |
| CPU / GPU DVFS | MT6895 3-cluster scheduling/DVFS + Mali-G610 TOP/STACK DVFS | <span class="yx-status verified">Verified</span> |
| GPU | Mali-G610, PanVK / Panthor paths | <span class="yx-status wip">In progress</span> |
| USB | MediaTek MTU3, CDC console | <span class="yx-status verified">Verified</span> |
| Power / Fast charge | MT6375 PD 3.0 PPS + SC8551 2:1 charge pump + BQ28Z610 | <span class="yx-status wip">In progress</span> |
| Audio | TFA9873, AFE / I2S + `PearlAudio.driver` | <span class="yx-status wip">In progress</span> |
| Haptics / LRA | AW86927 LRA + `VirtualAudioDevice_Actuator` HAL bridge | <span class="yx-status wip">In progress</span> |
| Bluetooth | MT6637 BGF / HCI bridge | <span class="yx-status wip">In progress</span> |
| Wi-Fi | MT6639 / SOC7_0, WFDMA | <span class="yx-status wip">In progress</span> |
| Baseband | MT6895 MD1 (CCIF / RPC / FS / MIPC / DPMAIF) | <span class="yx-status wip">In progress</span> |

## Boot chain

```text
Android boot v4
  -> LK2nd
  -> XNU
  -> launchd
  -> SpringBoard
```

LK2nd handles early display, input, the menu and handoff. XNU loads user space from `iosroot` and starts SpringBoard through launchd. For handoff details, see [Boot chain](/en/architecture/boot-chain) and [LK2nd](/en/architecture/lk2nd).

## Build

From the repository root:

```sh
./build.sh --list
./build.sh xiaomi-pearl debug
```

Build XNU separately:

```sh
python3 build/xnu-linux.py kernel \
  --device-config devices/mediatek/xiaomi-pearl/device.mk \
  --out out/xiaomi-pearl/xnu/linux \
  --jobs 8
```

For boot v4 packaging, flashing and log workflows, see [Build](/en/guide/building), [Boot](/en/guide/booting) and [Debugging](/en/guide/debugging). Actual paths are determined by the build logs.

## Evidence

Device conclusions should be supported by any one of the following:

- LK2nd serial logs or pstore / ramoops records.
- CDC console output or screenshots.
- XNU boot logs, build hashes or `build.json`.
- Reproducible host commands with full commit hashes.

::: danger Material not for publication
Do not copy Apple firmware, IPSW, root images, keybags, serial numbers, MAC addresses or calibration data to the site. Publish only the parts of logs and screenshots that can be made public.
:::

## Related pages

- [Boot arguments](/en/reference/boot-arguments)
