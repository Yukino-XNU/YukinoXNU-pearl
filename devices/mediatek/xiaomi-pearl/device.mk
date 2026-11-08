SOC_VENDOR := mediatek
SOC := MT6895
DEVICE_ALIASES := pearl
# Shown in bring-up log lines; generic code must not hardcode a model name.
DEVICE_CODENAME := pearl
# 1080x2460 ~6.6-inch panel: the iOS display node needs a non-zero DPI.
DISPLAY_DPI := 407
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
XNU_DEVICE_SOURCES += devices/mediatek/xiaomi-pearl/xnu_power.c
XNU_DEVICE_SOURCES += application/power/bq28z610.c
XNU_DEVICE_SOURCES += application/power/mt6375.c
XNU_DEVICE_SOURCES += application/power/kernel_battery.cpp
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

# Lets application/main.c call the Pearl-only touch preload.
PLATFORM_FLAGS += -DDEVICE_XIAOMI_PEARL=1

# Captured on pearl 2026-10-27:
#   fastboot getvar partition-size:boot_a -> 0x4000000 (64 MiB)
BOOT_PARTITION_SIZE := 67108864
