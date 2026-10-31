SOC_VENDOR := mediatek
SOC := MT6895
DEVICE_ALIASES := pearl
# Shown in bring-up log lines; generic code must not hardcode a model name.
DEVICE_CODENAME := pearl
# ramoops console zone on pearl (live DT mblock-10-pstore + kernel cmdline):
#   mem_address=0x48090000 mem_size=0xe0000 console_size=0x40000
# dmesg zone occupies the first 0x90000, so the console record starts here.
XNU_PSTORE_CONSOLE := 0x48120000
PLATFORM_CONFIG := platform/$(SOC_VENDOR)/$(SOC)/platform.mk
include $(PLATFORM_CONFIG)

# Bring-up profile: LK entry, UART log, memory plan and an optional framebuffer
# candidate. Diagnostics are opt-in; XNU native support and WiFi remain absent
# until their interfaces and hardware evidence exist.
DEVICE_DIAGNOSTICS := ramoops ramoops-watchdog probe
# XNU must be told all eight PEs: 4x Cortex-A78 + 4x Cortex-A55.
# Bring-up only: pearl has no MT6895/pearl XNU patch layers yet, so this
# produces a generic arm64 kernel that can be packed and launched but carries
# no pearl drivers. Flip to 0 again once the layers land and are verified.
XNU_NATIVE_SUPPORTED := 1
# Enables the LK-XNU early stage trace: the kernel calls back into LK, which
# paints "XNU early stage=XX" plus ESR/ELR/FAR on the inherited framebuffer.
XNU_BOOTSTRAP_DIAGNOSTIC := ramoops-watchdog
XNU_CPU_COUNT := 8
# Native XNU device layer: only a no-op touch backend so far.
XNU_DEVICE_SOURCES := devices/mediatek/xiaomi-pearl/xnu_touch.c
APPLICATION_MODULES := runtime fdt memory entropy pstore log cpu font simplefb memu spmi xnu

DEVICE_SOURCES := devices/mediatek/xiaomi-pearl/memory_map.c
DEVICE_SOURCES += devices/mediatek/xiaomi-pearl/framebuffer.c
DEVICE_SOURCES += devices/mediatek/xiaomi-pearl/input.c

# Captured on pearl 2026-10-27:
#   fastboot getvar partition-size:boot_a -> 0x4000000 (64 MiB)
BOOT_PARTITION_SIZE := 67108864
