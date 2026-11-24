/* pearl board power wiring, verified against the captured live FDT.
 *
 * Pearl uses the same charger/gauge pair as corot, but on MT6895's I2C
 * controllers:
 *   i2c@11280000  MT6375 PMIC / charger / Type-C   (address 0x34)
 *   i2c@11d04000  TI BQ28Z610 fuel gauge           (address 0x55)
 *
 * The controllers and their pins were already brought up by the stock
 * bootloader for the charging animation and the power-on battery check.  LK
 * therefore exports only the inherited controller windows; the XNU adapter
 * must not reset or change the timing of a live bus. The I2C7 main gate is
 * explicitly described; retained timing registers do not prove clock enable.
 */
#include <lk/xnu.h>
#include <lk/adt.h>
#include <lk/fdt.h>
#include <lk/memory.h>
#include <platform/watchdog.h>

static int same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

struct scan {
    unsigned bus;
    unsigned child;
    unsigned compatible;
    unsigned reg;
    unsigned disabled;
    unsigned found;
};

static int visit(const struct lk_fdt_event *e, void *arg)
{
    struct scan *s = arg;

    if (e->type == LK_FDT_NODE_BEGIN && e->depth == 2) {
        s->bus = same(e->name, "i2c@11280000") ? 1 :
                 same(e->name, "i2c@11d04000") ? 2 : 0;
        s->child = 0;
    }
    if (e->type == LK_FDT_NODE_BEGIN && e->depth == 3 && s->bus) {
        s->child = s->compatible = s->reg = s->disabled = 0;
        if (s->bus == 1 && same(e->name, "mt6375@34"))
            s->child = 1;
        if (s->bus == 2 && same(e->name, "bq28z610@55"))
            s->child = 2;
    }
    if (e->type == LK_FDT_PROPERTY && e->depth == 3 && s->child) {
        if (same(e->name, "compatible") && e->size &&
            e->value[e->size - 1] == 0) {
            if (s->child == 1 && same((const char *)e->value,
                                      "mediatek,mt6375"))
                s->compatible = 1;
            if (s->child == 2 &&
                (same((const char *)e->value, "bq28z610") ||
                 same((const char *)e->value, "ti,bq28z610")))
                s->compatible = 1;
        }
        const unsigned addresses[] = {0x34, 0x55};
        if (same(e->name, "reg") && e->size == 4 && !e->value[0] &&
            !e->value[1] && !e->value[2] &&
            e->value[3] == addresses[s->child - 1])
            s->reg = 1;
        if (same(e->name, "status") &&
            !(e->size == 5 && same((const char *)e->value, "okay")))
            s->disabled = 1;
    }
    if (e->type == LK_FDT_NODE_END && e->depth == 3 && s->child) {
        if (s->compatible && s->reg && !s->disabled)
            s->found |= 1U << (s->child - 1);
        s->child = 0;
    }
    return 0;
}

int lk_device_xnu_power(struct lk_adt_writer *w,
                        const struct lk_xnu_environment *env)
{
    struct scan scan = {0};
    if (!w || !env || !env->tree || lk_fdt_visit(env->tree, visit, &scan) ||
        (scan.found & 3U) != 3U)
        return 0;

    /* Six little-endian cells per bus: controller, clock-gate bank, gate bit,
     * SCL, SDA and pinmux function. I2C7 uses its documented IMPS bit4 gate;
     * the charger keeps its inherited clock. No clock divider is changed.
     * The pinmux values are the captured MT6895 I2C5/I2C7 functions and are
     * applied idempotently by the kernel adapter. */
    const lk_u32 resources[] = {
        0x11280000, 0, 0, 33, 34, 1,
        0x11d04000, 0x11d07000, 4, 29, 30, 1,
    };
    struct lk_memory_range watchdog;
    int have_watchdog = !mt6895_watchdog_resource(env->tree, &watchdog);
    return lk_adt_begin(w, "yukino-power") ||
        lk_adt_string(w, "compatible", "xiaomi,pearl-power") ||
        lk_adt_property(w, "i2c-resources", resources, sizeof(resources)) ||
        (have_watchdog && lk_adt_u64_pair(w, "watchdog-registers", watchdog.base, watchdog.size)) ||
        lk_adt_end(w);
}
