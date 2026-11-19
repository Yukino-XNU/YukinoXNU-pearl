/*
 * Read-only probe of the Pearl SOC7_0 / connsys power state.
 *
 * Lesson from xaga12/xaga13: touching the 0x18000000 conn window while the
 * connsys power domain is unverified wedges the AXI bus and stops the kernel
 * early in IOKit, before the log ring is initialized. corot first confirms
 * the power/pin state and only then touches the PCIe/ROM windows; do the
 * same here:
 *
 *   - map and read only the always-on SPM (0x1c001000), never the conn window;
 *   - only add conn accesses once the SOC7_0 connsys power sequence is known.
 *
 * No register is written.
 */
#include <IOKit/IOService.h>
#include <libkern/libkern.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>

extern "C" {
unsigned long ml_io_map(unsigned long, unsigned long);
int pearl_nv_probe(void);
void pearl_nv_publish(void);
}

static inline unsigned int
wifi_rd(volatile unsigned char *base, unsigned int offset)
{
    return *(volatile unsigned int *)(base + offset);
}

/* Called by the board IOService; runs only with yukino-wifi-probe=1. */
extern "C" void
yukino_wifi_probe(void)
{
    DTEntry node;
    const void *value;
    unsigned length;

    printf("YukinoXNU: WiFi probe start\n");

    if (SecureDTLookupEntry(NULL, "/wlan", &node) != kSuccess) {
        printf("YukinoXNU: WiFi /wlan missing\n");
        return;
    }
    if (SecureDTGetProperty(node, "compatible", &value, &length) != kSuccess ||
        length != sizeof("xiaomi,pearl-soc7-wifi") ||
        memcmp(value, "xiaomi,pearl-soc7-wifi", length)) {
        printf("YukinoXNU: WiFi /wlan not a Pearl SOC7 node\n");
        return;
    }

    unsigned long long banks[10];
    if (SecureDTGetProperty(node, "registers", &value, &length) != kSuccess ||
        length != sizeof(banks)) {
        printf("YukinoXNU: WiFi /wlan has no Pearl register map\n");
        return;
    }
    memcpy(banks, value, sizeof(banks));
    if (banks[6] != 0x1c001000ULL || banks[7] != 0x1000ULL) {
        printf("YukinoXNU: WiFi unexpected SPM bank; probe refused\n");
        return;
    }

    /* Map only the SPM (bank 3, 0x1c001000): always-on domain, safe to read.
     * Reading the 0x18000000 conn window with the domain off wedges AXI. */
    volatile unsigned char *spm =
        (volatile unsigned char *)ml_io_map(banks[6], banks[7]);
    if (!spm) {
        printf("YukinoXNU: WiFi SPM map failed %llx/%llx\n", banks[6], banks[7]);
        return;
    }

    unsigned int primary = wifi_rd(spm, 0xf34);
    unsigned int secondary = wifi_rd(spm, 0xf38);
    unsigned int spm_status = wifi_rd(spm, 0xe04);
    printf("YukinoXNU: WiFi SPM=%08x (conn window not touched)\n", spm_status);
    /* mt6895_pos_gen.c checks primary/secondary ACK at bits 30/31,
     * then releases the clock gate, isolation and reset in that order. */
    if (spm_status == 0xffffffffU) {
        printf("YukinoXNU: WiFi CONN power state unconfirmed (invalid read)\n");
    } else {
        printf("YukinoXNU: WiFi CONN power=%u/%u ack=%u/%u iso=%u clock_disabled=%u reset_released=%u\n",
            (spm_status >> 2) & 1, (spm_status >> 3) & 1,
            (spm_status >> 30) & 1, (spm_status >> 31) & 1,
            (spm_status >> 1) & 1, (spm_status >> 4) & 1, spm_status & 1);
    }
    /* Capture global SPM copies around CONN_PWR_CON. MT6895 scpsys uses
     * IS_PWR_CON_ON for CONN: only its local ACK30/31 are decoded above. */
    unsigned int primary_after = wifi_rd(spm, 0xf34);
    unsigned int secondary_after = wifi_rd(spm, 0xf38);
    printf("YukinoXNU: WiFi SPM global=%08x/%08x second=%08x/%08x stable=%u\n",
        primary, primary_after, secondary, secondary_after,
        primary != 0xffffffffU && secondary != 0xffffffffU &&
        primary == primary_after && secondary == secondary_after);
    printf("YukinoXNU: WiFi probe done; SOC7_0 power/firmware work pending\n");
}

/* Stage 1: KernelConfigTables matches this class, so the driver is linked for
 * real. The probe stays read-only and is gated on yukino-wifi-probe=1; a
 * failure therefore cannot disturb the verified touch/boot path. */
class YukinoWiFiHardware : public IOService {
    OSDeclareDefaultStructors(YukinoWiFiHardware);
public:
    bool start(IOService *provider) APPLE_KEXT_OVERRIDE {
        if (!IOService::start(provider)) return false;
        /* yukino_storage_rootdev normally reads NV during root mount. Keep an
         * idempotent fallback here, then publish the identity in a safe IOKit
         * service context before any radio probe or userland client. */
        pearl_nv_probe();
        pearl_nv_publish();
        int enabled = 0;
        if (PE_parse_boot_argn("yukino-wifi-probe", &enabled, sizeof(enabled)) &&
            (enabled >= 1 && enabled <= 8))
            yukino_wifi_probe();
        registerService();
        return true;
    }
};

OSDefineMetaClassAndStructors(YukinoWiFiHardware, IOService);
