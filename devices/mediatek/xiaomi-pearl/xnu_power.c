/* Pearl native power & fast-charge adapter.
 *
 * Inherited I2C controllers from LK ADT:
 *   i2c5 (0x11280000): MT6375 PMU/buck charger (0x34) + MT6375 TCPC PD (0x4e)
 *   i2c7 (0x11d04000): BQ28Z610 fuel gauge (0x55) + SC8551 Master 2:1 pump (0x66/0x65)
 *
 * Modes (PEARL> power [auto|buck|off], default = auto):
 *   0 (off)  : observe-only (legacy behavior)
 *   1 (buck) : MT6375 safe buck charging up to 15W (SDP 500mA / DCP 1.5A / Rp-3A 3A, CV 4.38V)
 *   2 (auto) : MT6375 buck + USB-PD 3.0 PPS & SC8551 2:1 direct-charge pump (up to ~28W single pump)
 */
#include <lk/xnu_power.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>
#include <libkern/libkern.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <string.h>

static LCK_GRP_DECLARE(power_lock_group, "pearl_power");
static LCK_MTX_DECLARE(power_lock, &power_lock_group);
static struct lk_battery_sample last_sample;
static int last_valid;

static struct lk_power_bus gauge;
static struct lk_power_bus charger;
static int ready, charger_open, gauge_open;
static unsigned sample_errors, charger_errors;

static int g_cp_present;
static unsigned g_cp_addr;
static unsigned g_cp_part;
static struct lk_sc8551_status g_cp;
static struct lk_pd_sink g_pd;

/* 0 = observe only, 1 = buck only, 2 = auto (buck + PPS SC8551 pump) */
static volatile int g_power_mode = 2;
static unsigned g_fastchg_started;

enum pearl_cp_stage {
    CP_STAGE_IDLE = 0,
    CP_STAGE_REQUESTING_PPS = 1,
    CP_STAGE_ACTIVE = 2,
};
static enum pearl_cp_stage g_cp_stage = CP_STAGE_IDLE;
static unsigned g_pps_vreq_mv;
static unsigned g_pps_ireq_ma;
static lk_u64 g_cp_active_since_ms;
static lk_u64 g_cp_last_enable_ms;
static unsigned g_cp_tune_steps;
static char g_last_cp_exit[24] = "none";
static unsigned g_last_cp_vbus, g_last_cp_vbat, g_last_cp_conv, g_last_cp_flt0, g_last_cp_flt1;
static char g_last_cp_err[24] = "none";
static unsigned g_last_cp_err_vbus, g_last_cp_err_ibus, g_last_cp_err_vbat;
static unsigned g_last_cp_err_conv, g_last_cp_err_flt0, g_last_cp_err_flt1, g_cp_exit_cnt;

static lk_u64
pearl_now_ms(void)
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return (lk_u64)(ns / 1000000ULL);
}

static int
read_gauge(struct lk_battery_sample *sample)
{
    struct lk_gauge_status status;
    int error = lk_bq28z610_sample_status(&gauge, 0x55, sample, &status);
    if (error && sample_errors++ < 4) {
        printf("YukinoXNU: PEARL gauge failure completed=%u register=%02x invalid=%02x\n",
            status.completed, status.failed_register, status.invalid_fields);
        yukino_i2c_diagnostic(&gauge);
    }
    if (!error)
        sample_errors = 0;
    return error;
}

static void
cp_force_off_locked(const char *reason, lk_u64 now_ms)
{
    if (g_cp_present) {
        (void)lk_sc8551_enable(&gauge, g_cp_addr, 0);
        g_cp.chg_enabled = 0;
        g_cp.switching = 0;
    }
    if (g_cp_stage != CP_STAGE_IDLE) {
        snprintf(g_last_cp_exit, sizeof(g_last_cp_exit), "%s", reason ? reason : "stop");
        g_last_cp_vbus = g_cp.vbus_mv;
        g_last_cp_vbat = g_cp.vbat_mv ? g_cp.vbat_mv : last_sample.voltage_mv;
        g_last_cp_conv = g_cp.conv_state;
        g_last_cp_flt0 = g_cp.flt_stat0;
        g_last_cp_flt1 = g_cp.flt_stat1;
        if (!reason || (strcmp(reason, "detached") != 0 && strcmp(reason, "mode") != 0)) {
            g_cp_exit_cnt++;
            snprintf(g_last_cp_err, sizeof(g_last_cp_err), "%s", reason ? reason : "stop");
            g_last_cp_err_vbus = g_cp.vbus_mv;
            g_last_cp_err_ibus = g_cp.ibus_ma;
            g_last_cp_err_vbat = g_last_cp_vbat;
            g_last_cp_err_conv = g_cp.conv_state;
            g_last_cp_err_flt0 = g_cp.flt_stat0;
            g_last_cp_err_flt1 = g_cp.flt_stat1;
        }
        printf("YukinoXNU: PEARL CP exit (%s) vbus=%umV ibus=%umA vbat=%umV conv=0x%02x flt=0x%02x/0x%02x\n",
            reason ? reason : "stop", g_cp.vbus_mv, g_cp.ibus_ma,
            g_last_cp_vbat, g_cp.conv_state, g_cp.flt_stat0, g_cp.flt_stat1);
        g_cp_stage = CP_STAGE_IDLE;
        if (g_pd.attached && g_pd.fixed5v_pos && g_pd.contract_pps) {
            (void)lk_mt6375_pd_request_fixed5v(&charger, 0x4e, &g_pd, g_pd.fixed5v_ma, now_ms);
        }
        (void)lk_mt6375_powerpath(&charger, 0x34, 1);
    }
}

static int
cp_safe_to_run(const struct lk_battery_sample *s, const struct lk_sc8551_status *cp)
{
    if (!s || (!s->external && !g_pd.attached) || !g_cp_present)
        return 0;
    if (s->voltage_mv < 3400U || s->voltage_mv > 4320U)
        return 0;
    if (s->soc >= 88U)
        return 0;
    if (s->temperature_decic < 100 || s->temperature_decic > 430)
        return 0;
    if (cp && (cp->fault_mask != 0U || cp->tdie_decic > 850))
        return 0;
    return 1;
}

static void
pearl_fastchg_thread(void *param __unused, wait_result_t wr __unused)
{
    unsigned sleep_ms = 500U;
    lk_u64 last_cp_sample_ms = 0;
    unsigned last_logged_pdos = 0;

    for (;;) {
        uint64_t deadline = 0;
        clock_interval_to_deadline(sleep_ms, NSEC_PER_MSEC, &deadline);
        (void)assert_wait_deadline((event_t)&g_pd, THREAD_UNINT, deadline);
        thread_block(THREAD_CONTINUE_NULL);

        lck_mtx_lock(&power_lock);
        if (!ready) {
            sleep_ms = 500U;
            lck_mtx_unlock(&power_lock);
            continue;
        }
        lk_u64 now_ms = pearl_now_ms();
        int mode = __atomic_load_n(&g_power_mode, __ATOMIC_RELAXED);

        /* Always step TCPC PD Sink parser when mode >= 1 so we discover Fixed 5V / PPS caps. */
        if (mode >= 1) {
            (void)lk_mt6375_pd_step(&charger, 0x4e, &g_pd, now_ms);
            if (!g_pd.attached)
                last_logged_pdos = 0;
            else if (g_pd.num_pdos && g_pd.num_pdos != last_logged_pdos) {
                last_logged_pdos = g_pd.num_pdos;
                printf("YukinoXNU: PEARL PD caps pdos=%u fixed5v=%umA pps=%u(%u..%umV %umA)\n",
                    g_pd.num_pdos, g_pd.fixed5v_ma, g_pd.pps_pos,
                    g_pd.pps_min_mv, g_pd.pps_max_mv, g_pd.pps_max_ma);
            }
        }

        if (g_cp_present && (g_pd.attached || (last_valid && last_sample.external)) &&
            (g_cp_stage == CP_STAGE_REQUESTING_PPS || now_ms >= last_cp_sample_ms + 200U)) {
            (void)lk_sc8551_sample(&gauge, g_cp_addr, &g_cp);
            last_cp_sample_ms = now_ms;
        }

        if (mode != 2 || !g_pd.attached || !last_valid) {
            cp_force_off_locked(mode != 2 ? "mode" : "detached", now_ms);
            /* If in buck mode and source gave caps, accept Fixed 5V once to keep PD link happy. */
            if (mode == 1 && g_pd.attached && g_pd.state == LK_PD_HAVE_CAPS && g_pd.fixed5v_pos) {
                (void)lk_mt6375_pd_request_fixed5v(&charger, 0x4e, &g_pd, g_pd.fixed5v_ma, now_ms);
            }
            goto next_sleep;
        }

        /* Always establish Fixed 5V explicit contract on initial Source_Capabilities first
         * (many PD 3.0 chargers reject direct PPS APDO requests before an explicit contract). */
        if (g_pd.state == LK_PD_HAVE_CAPS && g_pd.fixed5v_pos) {
            if (g_cp_stage != CP_STAGE_IDLE)
                cp_force_off_locked("re-caps", now_ms);
            (void)lk_mt6375_pd_request_fixed5v(&charger, 0x4e, &g_pd, g_pd.fixed5v_ma, now_ms);
            goto next_sleep;
        }

        /* Auto mode (2): prefer PPS + SC8551 2:1 pump when eligible; otherwise Fixed 5V. */
        int eligible = g_pd.pps_pos && !g_pd.pps_rejected && cp_safe_to_run(&last_sample, &g_cp) &&
            (g_cp_stage == CP_STAGE_ACTIVE || (last_sample.soc < 85U && last_sample.voltage_mv <= 4280U));

        if (!eligible) {
            cp_force_off_locked("window", now_ms);
            goto next_sleep;
        }

        if (g_cp_stage == CP_STAGE_IDLE) {
            if (g_pd.state == LK_PD_READY && !g_pd.contract_pps) {
                /* Disable MT6375 buck powerpath before requesting PPS so MT6375
                 * does not fight SC8551 on VBUS (matches Xiaomi pd_cp_manager).
                 * Pearl live.dts uses vbus_low_gap_div=400mV, vbus_high_gap_div=600mV. */
                (void)lk_mt6375_powerpath(&charger, 0x34, 0);
                unsigned vbat_ref = g_cp.vbat_mv ? g_cp.vbat_mv : last_sample.voltage_mv;
                g_pps_vreq_mv = vbat_ref * 2U + 450U;
                if (g_pps_vreq_mv < g_pd.pps_min_mv)
                    g_pps_vreq_mv = g_pd.pps_min_mv;
                g_pps_ireq_ma = 2500U;
                g_cp_tune_steps = 0;
                if (!lk_mt6375_pd_request_pps(&charger, 0x4e, &g_pd,
                        g_pps_vreq_mv, g_pps_ireq_ma, now_ms)) {
                    g_cp_stage = CP_STAGE_REQUESTING_PPS;
                    printf("YukinoXNU: PEARL CP requesting PPS %umV/%umA (vbat=%umV)\n",
                        g_pd.req_mv, g_pd.req_ma, vbat_ref);
                } else {
                    (void)lk_mt6375_powerpath(&charger, 0x34, 1);
                }
            }
        } else if (g_cp_stage == CP_STAGE_REQUESTING_PPS) {
            if (g_pd.contract_pps && g_pd.contract_ready) {
                unsigned vbat_ref = g_cp.vbat_mv ? g_cp.vbat_mv : last_sample.voltage_mv;
                unsigned target_min = vbat_ref * 2U + 350U;
                unsigned target_max = vbat_ref * 2U + 580U;
                int vbus_err_lo = (g_cp.conv_state & 0x20U) != 0U;
                int vbus_err_hi = (g_cp.conv_state & 0x10U) != 0U;
                if (!vbus_err_lo && !vbus_err_hi &&
                    g_cp.vbus_mv >= target_min && g_cp.vbus_mv <= target_max) {
                    if (!lk_sc8551_enable(&gauge, g_cp_addr, 1)) {
                        g_cp_stage = CP_STAGE_ACTIVE;
                        g_cp_active_since_ms = now_ms;
                        g_cp_last_enable_ms = now_ms;
                        printf("YukinoXNU: PEARL CP active vbus=%umV vbat=%umV\n",
                            g_cp.vbus_mv, vbat_ref);
                    } else {
                        cp_force_off_locked("enable-err", now_ms);
                    }
                } else if (now_ms >= g_pd.last_req_ms + 300U && g_cp_tune_steps < 10U) {
                    /* Closed-loop VBUS pre-tune (matching Xiaomi PD_PM_STATE_INIT_VBUS). */
                    g_cp_tune_steps++;
                    if ((vbus_err_lo || g_cp.vbus_mv < target_min) && g_pps_vreq_mv + 100U <= 9600U)
                        g_pps_vreq_mv += 100U;
                    else if ((vbus_err_hi || g_cp.vbus_mv > target_max) && g_pps_vreq_mv > g_pd.pps_min_mv + 100U)
                        g_pps_vreq_mv -= 100U;
                    (void)lk_mt6375_pd_request_pps(&charger, 0x4e, &g_pd,
                        g_pps_vreq_mv, g_pps_ireq_ma, now_ms);
                } else if (now_ms > g_pd.last_req_ms + 3000U) {
                    cp_force_off_locked("vbus-mismatch", now_ms);
                }
            } else if (now_ms > g_pd.last_req_ms + 3000U) {
                cp_force_off_locked("pps-timeout", now_ms);
            }
        } else if (g_cp_stage == CP_STAGE_ACTIVE) {
            /* Verify pump is still healthy and actually switching (never stall at 0A).
             * During the first 1.5s, retry CHG_EN at 300ms intervals like Xiaomi PD_PM_STATE_ENABLE_CP. */
            if (!g_pd.contract_pps || g_cp.fault_mask != 0U) {
                cp_force_off_locked("fault", now_ms);
            } else if ((!g_cp.chg_enabled || !g_cp.switching) &&
                       now_ms <= g_cp_active_since_ms + 1500U) {
                if (now_ms >= g_cp_last_enable_ms + 300U) {
                    g_cp_last_enable_ms = now_ms;
                    (void)lk_sc8551_enable(&gauge, g_cp_addr, 1);
                }
            } else if (now_ms > g_cp_active_since_ms + 2500U &&
                       (!g_cp.chg_enabled || !g_cp.switching)) {
                cp_force_off_locked(g_cp.chg_enabled ? "no-switch" : "wd-off", now_ms);
            } else {
                unsigned target_ibus = g_pd.pps_max_ma;
                if (target_ibus > 4200U)
                    target_ibus = 4200U;
                if (last_sample.temperature_decic >= 410 && target_ibus > 2000U)
                    target_ibus = 2000U;
                else if (last_sample.temperature_decic >= 390 && target_ibus > 3000U)
                    target_ibus = 3000U;

                /* Wait for any in-flight PPS Request -> ACCEPT -> PS_RDY transaction to finish
                 * and rate-limit closed-loop steps to >= 300ms so we never flood the charger. */
                if (g_pd.state == LK_PD_READY && g_pd.contract_ready) {
                    unsigned next_v = g_pps_vreq_mv;
                    int can_step = (now_ms >= g_pd.last_req_ms + 300U);
                    if (can_step && g_cp.switching) {
                        if (last_sample.voltage_mv >= 4300U || g_cp.ibus_ma > target_ibus + 100U) {
                            if (next_v > g_pd.pps_min_mv + 40U)
                                next_v -= 40U;
                        } else if (g_cp.ibus_ma + 150U < target_ibus && last_sample.voltage_mv < 4280U) {
                            unsigned step_mv = (g_cp.ibus_ma + 800U < target_ibus) ? 80U : 40U;
                            if (next_v + step_mv <= g_pd.pps_max_mv && next_v + step_mv <= 10500U)
                                next_v += step_mv;
                        }
                    }
                    int need_update = can_step && (next_v != g_pps_vreq_mv || target_ibus != g_pps_ireq_ma);
                    int need_keepalive = (now_ms >= g_pd.last_req_ms + 3000U);
                    if (need_update || need_keepalive) {
                        g_pps_vreq_mv = next_v;
                        g_pps_ireq_ma = target_ibus;
                        if (lk_mt6375_pd_request_pps(&charger, 0x4e, &g_pd,
                                g_pps_vreq_mv, g_pps_ireq_ma, now_ms)) {
                            cp_force_off_locked("pps-keepalive-err", now_ms);
                        }
                    }
                } else if (now_ms > g_pd.last_req_ms + 2500U) {
                    cp_force_off_locked("pps-req-timeout", now_ms);
                }
            }
        }

next_sleep:
        /* Poll at 10ms during active PD handshake to stay well inside 24-30ms tSenderResponse. */
        if (mode >= 1 && g_pd.attached &&
            (g_pd.state == LK_PD_HAVE_CAPS || g_pd.state == LK_PD_REQUEST_SENT ||
             g_pd.state == LK_PD_ACCEPTED || g_cp_stage == CP_STAGE_REQUESTING_PPS ||
             (g_pd.state == LK_PD_WAIT_SRC_CAP && now_ms < g_pd.last_rx_ms + 4000U))) {
            sleep_ms = 10U;
        } else {
            sleep_ms = 500U;
        }
        lck_mtx_unlock(&power_lock);
    }
}

int
yukino_power_open(void)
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
    charger_open = 1;
    if (!gauge_open && yukino_i2c_open(1, resources[6], resources[7], resources[8],
                        resources[9], resources[10], resources[11],
                        &gauge)) {
        printf("YukinoXNU: PEARL power i2c7 open failed\n");
        return -1;
    }
    gauge_open = 1;

    if (lk_mt6375_identify(&charger, 0x34))
        printf("YukinoXNU: PEARL MT6375 identification failed\n");

    if (!lk_sc8551_identify(&gauge, &g_cp_addr, &g_cp_part)) {
        g_cp_present = 1;
        g_cp.present = 1;
        g_cp.addr = g_cp_addr;
        g_cp.part_info = g_cp_part;
        if (!lk_sc8551_init_safe(&gauge, g_cp_addr)) {
            printf("YukinoXNU: PEARL SC8551 master ready addr=0x%02x part=0x%02x\n",
                g_cp_addr, g_cp_part);
        } else {
            printf("YukinoXNU: PEARL SC8551 init_safe failed addr=0x%02x\n", g_cp_addr);
        }
    } else {
        printf("YukinoXNU: PEARL SC8551 not detected on i2c7\n");
    }

    lk_mt6375_pd_reset(&g_pd);

    int boot_mode = 2;
    if (PE_parse_boot_argn("fastchg", &boot_mode, sizeof(boot_mode)) &&
        boot_mode >= 0 && boot_mode <= 2) {
        __atomic_store_n(&g_power_mode, boot_mode, __ATOMIC_RELAXED);
    }

    struct lk_battery_sample sample;
    if (read_gauge(&sample)) {
        printf("YukinoXNU: PEARL BQ28Z610 sample failed\n");
        return -1;
    }
    ready = 1;
    printf("YukinoXNU: PEARL battery source ready (%u%% %umV fastchg=%d cp=%d)\n",
           sample.soc, sample.voltage_mv, g_power_mode, g_cp_present);
    yukino_i2c_diagnostic(&gauge);

    if (!__atomic_exchange_n(&g_fastchg_started, 1U, __ATOMIC_ACQ_REL)) {
        thread_t th = THREAD_NULL;
        if (kernel_thread_start(pearl_fastchg_thread, NULL, &th) == KERN_SUCCESS)
            thread_deallocate(th);
    }
    return 0;
}

int
yukino_power_sample(struct lk_battery_sample *sample)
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

    sample->typec_current_ma = lk_mt6375_typec_current(&charger, 0x4e);

    int mode = __atomic_load_n(&g_power_mode, __ATOMIC_RELAXED);
    int chg_err = 0;

    if (g_cp_stage == CP_STAGE_ACTIVE || g_cp_stage == CP_STAGE_REQUESTING_PPS) {
        /* Charge pump owns power delivery; observe MT6375 without re-enabling buck. */
        chg_err = lk_mt6375_observe(&charger, 0x34, sample);
        if (!chg_err && g_cp_stage == CP_STAGE_ACTIVE && g_cp.chg_enabled) {
            sample->charging = 1;
            sample->input_limit_ma = g_pd.req_ma;
            sample->charge_limit_ma = g_cp.ibus_ma * 2U;
            sample->charge_inhibit = 0;
        }
    } else if (mode >= 1) {
        int pumps_off = g_cp_present ? lk_sc8551_is_off(&gauge, g_cp_addr) : 1;
        const struct lk_charge_limits pearl_limits = {
            .input_ma = 3000U,
            .charge_ma = 2500U,
            .derated_ma = 1000U,
            .cool_decic = 100,
            .warm_decic = 420,
        };
        unsigned pd_ma = (g_pd.attached && g_pd.fixed5v_pos && !g_pd.contract_pps) ?
            g_pd.fixed5v_ma : 0U;
        chg_err = lk_mt6375_poll_pearl(&charger, 0x34, sample, pumps_off,
            &pearl_limits, 4380U, pd_ma);
    } else {
        chg_err = lk_mt6375_observe(&charger, 0x34, sample);
    }

    if (chg_err) {
        if (charger_errors++ < 4) {
            printf("YukinoXNU: PEARL charger poll failed (mode=%d)\n", mode);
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
    } else {
        charger_errors = 0;
    }

    last_sample = *sample;
    last_valid = 1;
    lck_mtx_unlock(&power_lock);
    return 0;
}

int
yukino_power_last(struct lk_battery_sample *sample)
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

void
pearl_power_shell(const char *args, void (*out)(const char *))
{
    if (!out)
        return;
    while (args && *args == ' ')
        args++;
    if (args && !strcmp(args, "auto")) {
        __atomic_store_n(&g_power_mode, 2, __ATOMIC_RELAXED);
        out("OK power mode=auto (buck+pps-cp)\n");
        return;
    }
    if (args && !strcmp(args, "buck")) {
        __atomic_store_n(&g_power_mode, 1, __ATOMIC_RELAXED);
        out("OK power mode=buck (mt6375 only)\n");
        return;
    }
    if (args && !strcmp(args, "off")) {
        __atomic_store_n(&g_power_mode, 0, __ATOMIC_RELAXED);
        out("OK power mode=off (observe only)\n");
        return;
    }

    char buf[256];
    lck_mtx_lock(&power_lock);
    int mode = __atomic_load_n(&g_power_mode, __ATOMIC_RELAXED);
    snprintf(buf, sizeof(buf),
        "power mode=%s (%d) soc=%u%% vbat=%umV ibat=%dmA temp=%d.%dC usb=%u chg=%u\n",
        mode == 2 ? "auto" : mode == 1 ? "buck" : "off", mode,
        last_sample.soc, last_sample.voltage_mv, last_sample.current_ma,
        last_sample.temperature_decic / 10,
        (last_sample.temperature_decic < 0 ? -last_sample.temperature_decic : last_sample.temperature_decic) % 10,
        last_sample.external, last_sample.charging);
    out(buf);
    snprintf(buf, sizeof(buf),
        "  mt6375: state=%u bc12=%u rp=%umA in=%umA cc=%umA top=0x%02x inhibit=0x%02x\n",
        last_sample.charger_state, last_sample.bc12_port, last_sample.typec_current_ma,
        last_sample.input_limit_ma, last_sample.charge_limit_ma,
        last_sample.charger_top, last_sample.charge_inhibit);
    out(buf);
    snprintf(buf, sizeof(buf),
        "  pd: state=%u att=%u cc=%u rev=%u pdos=%u fixed5v=%umA pps=%u(%u..%umV %umA) req=%umV/%umA rdy=%u rej=%u\n",
        g_pd.state, g_pd.attached, g_pd.orientation + 1U, g_pd.spec_rev + 1U, g_pd.num_pdos,
        g_pd.fixed5v_ma, g_pd.pps_pos, g_pd.pps_min_mv, g_pd.pps_max_mv, g_pd.pps_max_ma,
        g_pd.req_mv, g_pd.req_ma, g_pd.contract_ready, g_pd.pps_rejected);
    out(buf);
    snprintf(buf, sizeof(buf),
        "  pd-diag: att=%u rx=%u(hdr=0x%04x) tx_s=%u/%u tx=%u/%u/%u hrst=%u rej=%u alert=0x%04x flt=0x%02x cc=0x%02x role=0x%02x pwr=0x%02x sys2=0x%02x phy8=0x%02x rxd=0x%02x last_pdos=%u pps=%u(%u..%umV %umA) cp_exit=%s(%u/%u conv=0x%02x flt=%02x/%02x)\n",
        g_pd.diag_attaches, g_pd.diag_rx_cnt, g_pd.diag_rx_hdr,
        g_pd.diag_tx_sent, g_pd.diag_tx_err,
        g_pd.diag_tx_ok, g_pd.diag_tx_fail, g_pd.diag_tx_disc,
        g_pd.diag_hrst, g_pd.diag_reject, g_pd.diag_alert_or, g_pd.diag_fault,
        g_pd.diag_cc, g_pd.diag_role, g_pd.diag_pwr, g_pd.diag_sys2,
        g_pd.diag_phy8, g_pd.diag_rx_det,
        g_pd.diag_last_pdos, g_pd.diag_last_pps_pos,
        g_pd.diag_last_pps_min, g_pd.diag_last_pps_max, g_pd.diag_last_pps_ma,
        g_last_cp_exit, g_last_cp_vbus, g_last_cp_vbat, g_last_cp_conv,
        g_last_cp_flt0, g_last_cp_flt1);
    out(buf);
    if (g_cp_present) {
        snprintf(buf, sizeof(buf),
            "  sc8551: addr=0x%02x part=0x%02x stage=%u en=%u sw=%u vbus=%umV ibus=%umA vbat=%umV tdie=%d.%dC fault=0x%02x err=%s#%u(%u/%umA/%u c=%02x f=%02x/%02x)\n",
            g_cp_addr, g_cp_part, (unsigned)g_cp_stage, g_cp.chg_enabled, g_cp.switching,
            g_cp.vbus_mv, g_cp.ibus_ma, g_cp.vbat_mv,
            g_cp.tdie_decic / 10,
            (g_cp.tdie_decic < 0 ? -g_cp.tdie_decic : g_cp.tdie_decic) % 10,
            g_cp.fault_mask, g_last_cp_err, g_cp_exit_cnt,
            g_last_cp_err_vbus, g_last_cp_err_ibus, g_last_cp_err_vbat,
            g_last_cp_err_conv, g_last_cp_err_flt0, g_last_cp_err_flt1);
    } else {
        snprintf(buf, sizeof(buf), "  sc8551: not detected on i2c7\n");
    }
    out(buf);
    lck_mtx_unlock(&power_lock);
}
