/* Pearl keypad / MT6363 buttons.
 *
 * These are the same verified sources used by the LK menu:
 *   volume-down: KPD KP_MEM1 bit 0 (active low)
 *   power:       MT6363 TOPSTATUS bit 1 (active low)
 *   volume-up:   MT6363 TOPSTATUS bit 3 (active low)
 *
 * The keypad was enabled by LK and the PMIF channel is inherited from the
 * boot chain; this adapter only samples, never reprograms a live PMIC.
 */
#include <lk/xnu_buttons.h>
#include <lk/xnu_pmif.h>
#include <libkern/libkern.h>
#include <pexpert/device_tree.h>

extern unsigned long ml_io_map(unsigned long, unsigned long);

static lk_uptr keypad;
static int pmic;

static int map_register(DTEntry node, const char *name, lk_u64 base,
                        lk_uptr *mapping)
{
    const void *property;
    unsigned length;
    lk_u64 pair[2];
    if (SecureDTGetProperty(node, name, &property, &length) != kSuccess ||
        length != sizeof(pair))
        return -1;
    memcpy(pair, property, sizeof(pair));
    if (pair[0] != base || pair[1] != 0x1000)
        return -1;
    if (mapping) {
        *mapping = ml_io_map(base, 0x1000);
        return *mapping ? 0 : -1;
    }
    return yukino_pmif_open(pair[0], pair[1]);
}

int yukino_buttons_open(void)
{
    DTEntry node;
    const void *kind;
    unsigned length;
    if (SecureDTLookupEntry(NULL, "/yukino-buttons", &node) != kSuccess)
        return 0;
    if (SecureDTGetProperty(node, "compatible", &kind, &length) != kSuccess ||
        length != sizeof("xiaomi,pearl-keys") ||
        memcmp(kind, "xiaomi,pearl-keys", length))
        return -1;

    if (map_register(node, "keypad-reg", 0x1c00e000, &keypad) ||
        !(*(volatile lk_u16 *)(keypad + 0x24) & 1))
        keypad = 0;

    unsigned char id;
    if (!map_register(node, "pmif-reg", 0x1c804000, NULL) &&
        !yukino_pmif_read(4, 0x0b, &id) && id == 0x63)
        pmic = 1;

    if (!keypad || !pmic)
        printf("YukinoXNU: buttons partial keypad=%u MT6363=%u\n",
               keypad != 0, pmic != 0);
    return keypad || pmic ? 1 : -1;
}

int yukino_buttons_sample(unsigned *pressed)
{
    unsigned result = 0;
    unsigned char state;
    int sampled = 0;
    if (!pressed || (!keypad && !pmic))
        return -1;
    /* keypad and PMIC are independent paths: a failure on one must not turn
     * the other path's keys into releases, or a PMIF glitch drops them all. */
    if (keypad) {
        if (!(*(volatile lk_u16 *)(keypad + 0x04) & 1))
            result |= 4;
        sampled = 1;
    }
    if (pmic) {
        if (!yukino_pmif_read(4, 0x1e, &state)) {
            if (!(state & 0x02))
                result |= 1;
            if (!(state & 0x08))
                result |= 2;
            sampled = 1;
        }
    }
    if (!sampled)
        return -1;
    *pressed = result;
    return 0;
}
