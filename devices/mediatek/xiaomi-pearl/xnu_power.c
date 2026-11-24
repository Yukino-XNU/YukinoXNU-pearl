/* Pearl native power source adapter.
 *
 * The LK ADT publishes the two inherited I2C controller windows (MT6375 on
 * i2c5, BQ28Z610 on i2c7).  This adapter only performs short read transfers
 * and observes the inherited MT6375 charger without programming charge limits
 * or stopping the charger as a side effect of sampling. Charge pump and
 * Type-C policy remain with their existing controller state.
 */
#include <lk/xnu_power.h>
#include <pexpert/device_tree.h>
#include <libkern/libkern.h>
#include <kern/locks.h>

static LCK_GRP_DECLARE(power_lock_group, "pearl_power");
static LCK_MTX_DECLARE(power_lock, &power_lock_group);
static struct lk_battery_sample last_sample;
static int last_valid;

static struct lk_power_bus gauge;
static struct lk_power_bus charger;
static int ready,charger_open,gauge_open;
static unsigned sample_errors,charger_errors;
static int read_gauge(struct lk_battery_sample *sample)
{
    struct lk_gauge_status status;
    int error=lk_bq28z610_sample_status(&gauge,0x55,sample,&status);
    if(error && sample_errors++<4){
        printf("YukinoXNU: PEARL gauge failure completed=%u register=%02x invalid=%02x\n",
            status.completed,status.failed_register,status.invalid_fields);
        yukino_i2c_diagnostic(&gauge);
    }
    if(!error)sample_errors=0;
    return error;
}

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
        0x11d04000, 0x11d07000, 4, 29, 30, 1,
    };
    if (memcmp(resources, expected, sizeof(resources)))
        return -1;

    if (!charger_open && yukino_i2c_open(0, resources[0], resources[1], resources[2],
                        resources[3], resources[4], resources[5],
                        &charger)) {
        printf("YukinoXNU: PEARL power i2c5 open failed\n");
        return -1;
    }
    charger_open=1;
    if (!gauge_open && yukino_i2c_open(1, resources[6], resources[7], resources[8],
                        resources[9], resources[10], resources[11],
                        &gauge)) {
        printf("YukinoXNU: PEARL power i2c7 open failed\n");
        return -1;
    }
    gauge_open=1;

    /* A charger identification failure is recoverable: the gauge still gives
     * the kernel a valid battery source.  It will be reported as not charging
     * until the charger can be read. */
    if (lk_mt6375_identify(&charger, 0x34))
        printf("YukinoXNU: PEARL MT6375 identification failed\n");

    struct lk_battery_sample sample;
    if (read_gauge(&sample)) {
        printf("YukinoXNU: PEARL BQ28Z610 sample failed\n");
        return -1;
    }
    ready = 1;
    printf("YukinoXNU: PEARL battery source ready (%u%% %umV)\n",
           sample.soc, sample.voltage_mv);
    yukino_i2c_diagnostic(&gauge);
    return 0;
}

int yukino_power_sample(struct lk_battery_sample *sample)
{
    if (!sample)
        return -1;
    lck_mtx_lock(&power_lock);
    if (!ready) {
        lck_mtx_unlock(&power_lock);
        return -1;
    }
    if (read_gauge(sample)) {
        lck_mtx_unlock(&power_lock);
        return -1;
    }

    /* Cable presence/charging comes from PMU status. A separate Type-C
     * advertisement is not needed for observation and is not a charge limit. */
    sample->typec_current_ma = 0;
    /* Observe actual cable/charger state independently of charge control.
     * The old unconditional pumps_off=0 poll disabled the inherited buck
     * every2s and always reported not charging. This board does not own the
     * pumps/Type-C policy; do not alter those controllers to report status. */
    if (lk_mt6375_observe(&charger, 0x34, sample)) {
        if(charger_errors++<4){
            printf("YukinoXNU: PEARL charger observation failed; no charge-control writes\n");
            yukino_i2c_diagnostic(&charger);
        }
        sample->external = 0;
        sample->charging = 0;
        sample->charger_enabled = 0;
        sample->charger_state = 0;
        sample->bc12_port = 0;
        sample->charger_top = 0;
        sample->charger_aicr = 0;
        sample->input_limit_ma = 0;
        sample->charge_limit_ma = 0;
        sample->charge_inhibit |= LK_CHARGE_NO_INPUT;
    }else charger_errors=0;
    last_sample = *sample;
    last_valid = 1;
    lck_mtx_unlock(&power_lock);
    return 0;
}

int yukino_power_last(struct lk_battery_sample *sample)
{
    if (!sample)
        return -1;
    lck_mtx_lock(&power_lock);
    int valid = last_valid;
    if (valid)
        *sample = last_sample;
    lck_mtx_unlock(&power_lock);
    return valid ? 0 : -1;
}
