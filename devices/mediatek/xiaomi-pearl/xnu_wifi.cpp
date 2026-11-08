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
#include <libkern/libkern.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>

extern "C" {
unsigned long ml_io_map(unsigned long, unsigned long);
}

static inline unsigned int
wifi_rd(volatile unsigned char *base, unsigned int offset)
{
    return *(volatile unsigned int *)(base + offset);
}

/* Called by YukinoPlatformExpert::start(); runs only with yukino-wifi-probe=1. */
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

    /* Map only the SPM (bank 3, 0x1c001000): always-on domain, safe to read.
     * Reading the 0x18000000 conn window with the domain off wedges AXI. */
    volatile unsigned char *spm =
        (volatile unsigned char *)ml_io_map(banks[6], banks[7]);
    if (!spm) {
        printf("YukinoXNU: WiFi SPM map failed %llx/%llx\n", banks[6], banks[7]);
        return;
    }

    unsigned int spm_status = wifi_rd(spm, 0xe04);
    printf("YukinoXNU: WiFi SPM=%08x (conn window not touched)\n", spm_status);
    printf("YukinoXNU: WiFi probe done; SOC7_0 power/firmware work pending\n");
}
