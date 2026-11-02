/* Pearl native power source adapter.
 *
 * The LK ADT publishes the two inherited I2C controller windows (MT6375 on
 * i2c5, BQ28Z610 on i2c7).  This adapter only performs short read transfers
 * and the ordinary MT6375 charge-limit programming already validated for the
 * corot port.  No fast-charge pump or Type-C contract is claimed: the SC8551
 * pumps are left alone and charging is inhibited unless the measured sample
 * is safe for the ordinary buck path.
 */
#include <lk/xnu_power.h>
#include <pexpert/device_tree.h>
#include <libkern/libkern.h>

static struct lk_power_bus gauge;
static struct lk_power_bus charger;
static int ready;

/* Conservative source-side limits.  The stock 5 V input path is used only
 * after the charger reports a real external source. */
static const struct lk_charge_limits limits = {500, 500, 500, 100, 400};

int yukino_power_open(void)
{
    DTEntry node;
    const void *property;
    unsigned length;
    lk_u32 resources[12];

    if (ready)
        return 0;
    if (SecureDTLookupEntry(NULL, "/yukino-power", &node) != kSuccess)
        return 1;
    if (SecureDTGetProperty(node, "compatible", &property, &length) != kSuccess ||
        length != sizeof("xiaomi,pearl-power") ||
        memcmp(property, "xiaomi,pearl-power", length))
        return -1;
    if (SecureDTGetProperty(node, "i2c-resources", &property, &length) != kSuccess ||
        length != sizeof(resources))
        return -1;
    memcpy(resources, property, sizeof(resources));
    const lk_u32 expected[] = {
        0x11280000, 0, 0, 33, 34, 1,
        0x11d04000, 0, 0, 29, 30, 1,
    };
    if (memcmp(resources, expected, sizeof(resources)))
        return -1;

    if (yukino_i2c_open(0, resources[0], resources[1], resources[2],
                        resources[3], resources[4], resources[5],
                        &charger)) {
        printf("YukinoXNU: PEARL power i2c5 open failed\n");
        return -1;
    }
    if (yukino_i2c_open(1, resources[6], resources[7], resources[8],
                        resources[9], resources[10], resources[11],
                        &gauge)) {
        printf("YukinoXNU: PEARL power i2c7 open failed\n");
        return -1;
    }

    /* A charger identification failure is recoverable: the gauge still gives
     * the kernel a valid battery source.  It will be reported as not charging
     * until the charger can be read. */
    if (lk_mt6375_identify(&charger, 0x34))
        printf("YukinoXNU: PEARL MT6375 identification failed\n");

    struct lk_battery_sample sample;
    if (lk_bq28z610_sample(&gauge, 0x55, &sample)) {
        printf("YukinoXNU: PEARL BQ28Z610 sample failed\n");
        return -1;
    }
    ready = 1;
    printf("YukinoXNU: PEARL battery source ready (%u%% %umV)\n",
           sample.soc, sample.voltage_mv);
    return 0;
}

int yukino_power_sample(struct lk_battery_sample *sample)
{
    if (!ready || !sample)
        return -1;
    if (lk_bq28z610_sample(&gauge, 0x55, sample))
        return -1;

    sample->typec_current_ma = lk_mt6375_typec_current(&charger, 0x4e);
    /* pumps_off=0 is deliberate: Pearl has external SC8551 charge pumps
     * which this adapter does not own.  Never enable the ordinary buck while
     * an unverified pump path could be active.  The MT6375 stop path keeps
     * the pack safe and still lets iOS read a real gauge sample. */
    if (lk_mt6375_poll_limits(&charger, 0x34, sample, 0, &limits)) {
        sample->external = 0;
        sample->charging = 0;
        sample->charger_enabled = 0;
        sample->charger_state = 0;
        sample->bc12_port = 0;
        sample->charger_top = 0;
        sample->charger_aicr = 0;
        sample->input_limit_ma = 100;
        sample->charge_limit_ma = 500;
        sample->charge_inhibit |= LK_CHARGE_PUMPS;
    }
    return 0;
}
