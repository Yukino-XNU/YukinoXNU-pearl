PLATFORM_SOURCES := platform/mediatek/MT6895/early.c
PLATFORM_SOURCES += platform/mediatek/MT6895/watchdog.c
PLATFORM_INCLUDES := platform/mediatek/MT6895/include

# PLATFORM_VIRTUAL_TIMER_IRQ is intentionally unset. pearl's live FDT exposes
# timer PPIs 13/14/11/10, but the GIC INTID mapping has not been verified for
# this port yet.
#
# BOOT_KERNEL_COMPRESSION is intentionally unset until the stock boot header
# and the vendor_boot DT table are parsed for this product.

# Native XNU platform layer. Bring-up scope: only the inherited framebuffer
# handoff exists; UFS/storage/PCIe/i2c platform files are still missing and
# must land here before a pearl kernel can do more than start.
XNU_PLATFORM_SOURCES := platform/mediatek/MT6895/xnu_console.c
XNU_PLATFORM_SOURCES += platform/mediatek/MT6895/ufs.c
XNU_PLATFORM_SOURCES += platform/mediatek/MT6895/xnu_storage.c
XNU_PLATFORM_SOURCES += platform/mediatek/MT6895/kernel_i2c.c
XNU_PLATFORM_SOURCES += application/i2c/mediatek.c
# MTK GPIO set/clear-alias helpers used by the opt-in speaker probe.
XNU_PLATFORM_SOURCES += application/gpio/mediatek.c
XNU_PLATFORM_SOURCES += application/spi/mediatek.c
XNU_PLATFORM_SOURCES += application/spmi/pmif.c
XNU_PLATFORM_SOURCES += application/spmi/kernel_pmif.c
XNU_SOURCE_MAP += platform/mediatek/MT6895/xnu_console.c=osfmk/arm64/yukino_display.c \
    platform/mediatek/MT6895/ufs.c=libkern/yukino/platform_ufs.c \
    platform/mediatek/MT6895/xnu_storage.c=libkern/yukino/platform_xnu_storage.c
