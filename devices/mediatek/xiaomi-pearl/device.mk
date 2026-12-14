SOC_VENDOR := mediatek
SOC := MT6895
DEVICE_ALIASES := pearl
# Shown in bring-up log lines; generic code must not hardcode a model name.
DEVICE_CODENAME := pearl
DEVICE_MODEL_NUMBER := 23054RA19C
# 1080x2460 ~6.6-inch panel: the iOS display node needs a non-zero DPI.
DISPLAY_DPI := 407
# Retain the iPhone X's 375-point width/status-bar profile. The 854-point
# canvas height matches Pearl's panel ratio to within 0.02%, avoiding the
# visibly tall UI produced by stretching the original 812-point canvas.
DISPLAY_CANVAS_WIDTH := 1125
DISPLAY_CANVAS_HEIGHT := 2562
DISPLAY_CANVAS_DPI := 458
# ramoops console zone on pearl (live DT mblock-10-pstore + kernel cmdline):
#   mem_address=0x48090000 mem_size=0xe0000 console_size=0x40000
# dmesg zone occupies the first 0x90000, so the console record starts here.
XNU_PSTORE_CONSOLE := 0x48120000
PLATFORM_CONFIG := platform/$(SOC_VENDOR)/$(SOC)/platform.mk
include $(PLATFORM_CONFIG)

# Bring-up profile: LK entry, UART log, memory plan and an optional framebuffer
# candidate. Diagnostics are opt-in.
DEVICE_DIAGNOSTICS := ramoops ramoops-watchdog ramoops-display probe
# XNU must be told all eight PEs: 4x Cortex-A78 + 4x Cortex-A55.
XNU_NATIVE_SUPPORTED := 1
# Use the MT6895-specific PEARL board configuration (64-byte cache lines,
# two clusters, GIC PPI numbering) while retaining the generic VMAPPLE
# source feature profile.
XNU_MACHINE_CONFIG := VMAPPLE
# Enables the LK-XNU early stage trace: the kernel calls back into LK, which
# paints "XNU early stage=XX" plus ESR/ELR/FAR on the inherited framebuffer.
XNU_BOOTSTRAP_DIAGNOSTIC := ramoops-watchdog
XNU_CPU_COUNT := 8
# Native root partition selected by the UFS driver overlay.
XNU_UFS_ROOT_PARTITION := iosroot
# Native XNU device layer. The pearl kernel overlay under xnu/source carries the
# UFS root driver, framebuffer/surface drivers and the remaining bring-up.
XNU_DEVICE_SOURCES := devices/mediatek/xiaomi-pearl/xnu_touch.c
XNU_DEVICE_SOURCES += devices/mediatek/xiaomi-pearl/xnu_buttons.c
XNU_DEVICE_SOURCES += devices/mediatek/xiaomi-pearl/xnu_cdc_control.c
XNU_DEVICE_SOURCES += devices/mediatek/xiaomi-pearl/xnu_ui_inventory.c
XNU_DEVICE_SOURCES += application/include/lk/pearl_cdc_control.h
XNU_DEVICE_SOURCES += application/include/lk/pearl_screen.h
XNU_DEVICE_SOURCES += application/include/lk/pearl_control_codec.h
XNU_DEVICE_SOURCES += devices/mediatek/xiaomi-pearl/xnu_power.c
XNU_DEVICE_SOURCES += application/power/bq28z610.c
XNU_DEVICE_SOURCES += application/power/mt6375.c
XNU_DEVICE_SOURCES += application/power/mt6375_pd.c
XNU_DEVICE_SOURCES += application/power/sc8551.c
XNU_DEVICE_SOURCES += application/power/kernel_battery.cpp
XNU_DEVICE_SOURCES += devices/mediatek/xiaomi-pearl/xnu_backlight.c
XNU_DEVICE_SOURCES += application/backlight/lm36273.c
XNU_DEVICE_SOURCES += application/backlight/kernel_backlight.cpp
XNU_DEVICE_SOURCES += application/include/lk/pearl_backlight.h
XNU_DEVICE_SOURCES += application/include/lk/pearl_backlight_levels.h
# Stage 1 Wi-Fi probe: the only YukinoWiFiHardware implementation for Pearl.
XNU_DEVICE_SOURCES += application/wifi/kernel_network.cpp
XNU_DEVICE_SOURCES += application/wifi/kernel_stack.cpp
XNU_DEVICE_SOURCES += application/wifi/kernel_log.c
XNU_DEVICE_SOURCES += application/wifi/ios.c
XNU_DEVICE_SOURCES += application/wifi/scan.c
XNU_DEVICE_SOURCES += application/wifi/station_wire.c
XNU_DEVICE_SOURCES += application/wifi/station.c
XNU_DEVICE_SOURCES += application/wifi/station_crypto.c
XNU_DEVICE_SOURCES += application/wifi/pearl_station.c
XNU_DEVICE_SOURCES += devices/mediatek/xiaomi-pearl/xnu_wifi.cpp
XNU_DEVICE_SOURCES += devices/mediatek/xiaomi-pearl/xnu_wifi_live.c
XNU_DEVICE_SOURCES += devices/mediatek/xiaomi-pearl/xnu_wifi_power.c
XNU_DEVICE_SOURCES += devices/mediatek/xiaomi-pearl/xnu_bluetooth.c
XNU_DEVICE_SOURCES += devices/mediatek/xiaomi-pearl/xnu_bluetooth_bridge.c
XNU_DEVICE_SOURCES += application/bluetooth/pearl_bt.c
XNU_DEVICE_SOURCES += application/bluetooth/pearl_bt_cmdbt.h
XNU_DEVICE_SOURCES += application/include/lk/pearl_bluetooth.h
XNU_DEVICE_SOURCES += devices/mediatek/xiaomi-pearl/xnu_wifi_stage.c
XNU_DEVICE_SOURCES += devices/mediatek/xiaomi-pearl/xnu_wifi_rom.c
XNU_DEVICE_SOURCES += application/wifi/pearl_firmware.c
XNU_DEVICE_SOURCES += application/wifi/pearl_memory.c
XNU_DEVICE_SOURCES += application/wifi/pearl_stage.c
XNU_DEVICE_SOURCES += application/wifi/pearl_rom.c
XNU_DEVICE_SOURCES += application/wifi/pearl_hif.c
XNU_DEVICE_SOURCES += application/wifi/pearl_wfdma.c
XNU_DEVICE_SOURCES += application/wifi/pearl_nv.c
XNU_DEVICE_SOURCES += application/wifi/nvram.c
XNU_DEVICE_SOURCES += application/wifi/firmware.c
XNU_DEVICE_SOURCES += application/xnu/kernel_nv.c
XNU_DEVICE_SOURCES += application/xnu/kernel_nv_publish.cpp
XNU_DEVICE_SOURCES += application/include/lk/pearl_nv.h
XNU_DEVICE_SOURCES += application/fdt/fdt.c
XNU_DEVICE_SOURCES += application/include/lk/pearl_wifi_memory.h
XNU_DEVICE_SOURCES += application/include/lk/pearl_wifi_firmware.h
XNU_DEVICE_SOURCES += application/include/lk/pearl_wifi_stage.h
XNU_DEVICE_SOURCES += application/include/lk/pearl_wifi_rom.h
XNU_DEVICE_SOURCES += application/include/lk/pearl_wifi_hif.h
XNU_DEVICE_SOURCES += application/include/lk/pearl_wifi_wfdma.h
XNU_DEVICE_SOURCES += application/include/lk/pearl_wifi_live.h
XNU_DEVICE_SOURCES += application/include/lk/pearl_wifi_checkpoint.h
# Opt-in MT6895 SCP state probe and native RV55 mailbox bring-up.
XNU_DEVICE_SOURCES += devices/mediatek/xiaomi-pearl/xnu_scp.c
XNU_DEVICE_SOURCES += devices/mediatek/xiaomi-pearl/scp_protocol.c
XNU_DEVICE_SOURCES += application/include/lk/pearl_scp.h
XNU_DEVICE_SOURCES += application/include/lk/pearl_sensors.h
XNU_DEVICE_SOURCES += devices/mediatek/xiaomi-pearl/sensor_values.c
XNU_DEVICE_SOURCES += application/hid/pearl_sensors.cpp
# Native MT6895 MD1 CCCI/CCIF/RPC/FS/AT/MIPC + DPMAIF v3 driver.
XNU_DEVICE_SOURCES += application/include/lk/pearl_modem.h
XNU_DEVICE_SOURCES += application/include/lk/pearl_modem_proto.h
XNU_DEVICE_SOURCES += application/modem/pearl_modem_proto.c
XNU_DEVICE_SOURCES += devices/mediatek/xiaomi-pearl/xnu_modem.c
XNU_DEVICE_SOURCES += devices/mediatek/xiaomi-pearl/xnu_modem_dpmaif.c
XNU_DEVICE_SOURCES += devices/mediatek/xiaomi-pearl/xnu_ip_appender.cpp
# Read-only MT6895 CPU frequency-domain snapshot.
XNU_DEVICE_SOURCES += devices/mediatek/xiaomi-pearl/xnu_cpufreq.c
# Opt-in MT6895 GPU snapshot and GPUEB power handshake.
XNU_DEVICE_SOURCES += devices/mediatek/xiaomi-pearl/xnu_gpu.c
XNU_DEVICE_SOURCES += devices/mediatek/xiaomi-pearl/xnu_gpueb.c
XNU_DEVICE_SOURCES += application/include/lk/pearl_clock.h
XNU_DEVICE_SOURCES += application/include/lk/pearl_gpu_memory.h
XNU_DEVICE_SOURCES += devices/mediatek/xiaomi-pearl/pearl_gpu/pearl.mali610.c
XNU_DEVICE_SOURCES += devices/mediatek/xiaomi-pearl/pearl_gpu/pearl.mali610.cpp
XNU_DEVICE_SOURCES += devices/mediatek/xiaomi-pearl/pearl_gpu/pearl_iosurface.cpp
XNU_DEVICE_SOURCES += devices/mediatek/xiaomi-pearl/pearl_gpu/pearl_gpu_glue.c
XNU_DEVICE_SOURCES += application/include/lk/pearl_dyld_policy.h
XNU_DEVICE_SOURCES += devices/mediatek/xiaomi-pearl/xnu_csf.c
XNU_DEVICE_SOURCES += application/gpu/pearl_csf.c
XNU_DEVICE_SOURCES += application/gpu/pearl_native.cpp
XNU_DEVICE_SOURCES += application/gpu/pearl_gpu_install.c
XNU_DEVICE_SOURCES += application/include/lk/pearl_gpu_assets.h
XNU_DEVICE_SOURCES += application/include/lk/pearl_gpu_readback.h
XNU_DEVICE_SOURCES += devices/mediatek/xiaomi-pearl/xnu_display.c
XNU_DEVICE_SOURCES += application/display/pearl_display_probe.c
XNU_DEVICE_SOURCES += application/display/pearl_display_flip.c
XNU_DEVICE_SOURCES += application/include/lk/pearl_display_probe.h
XNU_DEVICE_SOURCES += application/include/lk/pearl_display_flip.h
# Speaker (xaga 17e8bb0 port): TFA9873 ID probe (audio-probe=1); AFE DL1/I2S3,
# TFA9873 init and the /dev/redwood-audio sink (=2); plus test beeps (=3).
XNU_DEVICE_SOURCES += devices/mediatek/xiaomi-pearl/xnu_audio.c
XNU_DEVICE_SOURCES += devices/mediatek/xiaomi-pearl/xnu_haptic.c
XNU_DEVICE_SOURCES += application/audio/pearl_audio_probe.c
XNU_DEVICE_SOURCES += application/include/lk/pearl_audio_probe.h
# iOS output: PearlAudio.driver (build/pearl-audio) installed at root mount.
XNU_DEVICE_SOURCES += application/audio/pearl_audio_install.c
XNU_DEVICE_SOURCES += application/audio/pearl_audio_hal_validate.c
XNU_DEVICE_SOURCES += application/include/lk/pearl_audio_hal.h
XNU_DEVICE_SOURCES += application/include/lk/arm64_user_cache.h
# Explicitly prepared local functional-test bundle; absent for normal builds.
ifneq ($(wildcard out/pearl/gpu-userspace/pearl_gpu_bundle.c),)
XNU_DEVICE_SOURCES += out/pearl/gpu-userspace/pearl_gpu_bundle.c
endif
ifneq ($(wildcard out/pearl/gpu-userspace/pearl_metal_bundle.c),)
XNU_DEVICE_SOURCES += out/pearl/gpu-userspace/pearl_metal_bundle.c
endif
ifneq ($(wildcard out/pearl/gpu-userspace/pearl_launchd_cache.c),)
XNU_DEVICE_SOURCES += out/pearl/gpu-userspace/pearl_launchd_cache.c
endif
# Generated by build/pearl-audio/build.py; absent means no HAL install.
ifneq ($(wildcard out/pearl/audio-hal/pearl_audio_bundle.c),)
XNU_DEVICE_SOURCES += out/pearl/audio-hal/pearl_audio_bundle.c
endif
APPLICATION_MODULES := runtime fdt memory entropy pstore log cpu font simplefb memu spmi xnu

DEVICE_SOURCES := devices/mediatek/xiaomi-pearl/memory_map.c
DEVICE_SOURCES += devices/mediatek/xiaomi-pearl/framebuffer.c
DEVICE_SOURCES += devices/mediatek/xiaomi-pearl/input.c
DEVICE_SOURCES += devices/mediatek/xiaomi-pearl/power.c
DEVICE_SOURCES += devices/mediatek/xiaomi-pearl/touch.c
DEVICE_SOURCES += devices/mediatek/xiaomi-pearl/lk_touch.c
DEVICE_SOURCES += devices/mediatek/xiaomi-pearl/lk_nvt_fw01.c
# Publish only the Wi-Fi compatible node; the address table lives in the XNU board code.
DEVICE_SOURCES += devices/mediatek/xiaomi-pearl/wifi.c
DEVICE_SOURCES += application/wifi/pearl_memory.c
DEVICE_SOURCES += devices/mediatek/xiaomi-pearl/gpu.c
DEVICE_SOURCES += devices/mediatek/xiaomi-pearl/scp.c
DEVICE_SOURCES += devices/mediatek/xiaomi-pearl/scp_protocol.c
DEVICE_SOURCES += devices/mediatek/xiaomi-pearl/modem.c
DEVICE_SOURCES += devices/mediatek/xiaomi-pearl/modem_protocol.c

# Lets application/main.c call the Pearl-only touch preload.
PLATFORM_FLAGS += -DDEVICE_XIAOMI_PEARL=1

# Captured on pearl 2026-10-27:
#   fastboot getvar partition-size:boot_a -> 0x4000000 (64 MiB)
BOOT_PARTITION_SIZE := 67108864
