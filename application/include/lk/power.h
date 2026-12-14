#pragma once
#include <lk/types.h>

/* Chip protocols use short I2C transfers; platform code owns bus serialization. */
struct lk_power_bus {
    void *context;
    int (*transfer)(void *,unsigned,const unsigned char *,unsigned,unsigned char *,unsigned);
};
struct lk_battery_sample {
    unsigned soc, voltage_mv, remaining_mah, full_mah, design_mah, cycles;
    int current_ma, average_ma, temperature_decic;
    unsigned full, external, charging, charger_state, input_limit_ma;
    unsigned charge_inhibit, charger_enabled, bc12_port, typec_current_ma;
    unsigned charger_top, charger_aicr;
    unsigned charge_limit_ma;
};
/* Board limits cap the source advertisement; thermal derating never raises it. */
struct lk_charge_limits {
    unsigned input_ma,charge_ma,derated_ma;
    int cool_decic,warm_decic;
};
enum lk_charge_inhibit {
    LK_CHARGE_NO_INPUT=1, LK_CHARGE_PUMPS=2, LK_CHARGE_TEMPERATURE=4,
    LK_CHARGE_VOLTAGE=8, LK_CHARGE_FAULT=16, LK_CHARGE_OTG=32, LK_CHARGE_BATFET=64
};
int lk_bq28z610_sample(const struct lk_power_bus *,unsigned,struct lk_battery_sample *);
/* Diagnostic variant preserves out on failure. failed_register=0xff means
 * transfers completed but the measured fields failed validation. */
struct lk_gauge_status {unsigned completed,failed_register,invalid_fields;};
int lk_bq28z610_sample_status(const struct lk_power_bus *,unsigned,
    struct lk_battery_sample *,struct lk_gauge_status *);
int lk_mt6375_identify(const struct lk_power_bus *,unsigned);
/* Observe the inherited charger without changing charge, watchdog, pump or
 * Type-C settings. A failed observation preserves the caller's sample. */
int lk_mt6375_observe(const struct lk_power_bus *,unsigned,struct lk_battery_sample *);
/* A caller must establish that external charge pumps are off first. */
int lk_mt6375_poll(const struct lk_power_bus *,unsigned,struct lk_battery_sample *,int);
int lk_mt6375_poll_limits(const struct lk_power_bus *,unsigned,struct lk_battery_sample *,int,
                         const struct lk_charge_limits *);
int lk_mt6375_stop(const struct lk_power_bus *,unsigned);
/* Enable/disable MT6375 buck power-path (F_BUCK_EN/F_CHG_EN in CHG_TOP1 0x20).
 * Must be disabled before SC8551 2:1 charge pump startup (matches Xiaomi pd_cp_manager). */
int lk_mt6375_powerpath(const struct lk_power_bus *,unsigned,int enable);
int lk_mt6375_bc12(const struct lk_power_bus *,unsigned,int);
/* Read-only TCPCI sink advertisement; zero on absent/invalid/unresolved CC.
 * No PD contract is negotiated and the caller still caps its own current. */
unsigned lk_mt6375_typec_current(const struct lk_power_bus *,unsigned);
/* Pearl buck-charging helper with configurable CV (3900..4450 mV) and
 * SDP 500 mA / CDP-DCP 1500 mA / Type-C Rp or PD 3000 mA current ceilings. */
int lk_mt6375_poll_pearl(const struct lk_power_bus *,unsigned,struct lk_battery_sample *,
    int pumps_off,const struct lk_charge_limits *,unsigned cv_mv,unsigned pd_ma);

/* Southchip SC8551 2:1 switched-capacitor charge pump (I2C 0x66 / 0x65). */
struct lk_sc8551_status {
    unsigned present, addr, part_info;
    unsigned chg_enabled, switching, conv_state, fault_mask, flt_stat0, flt_stat1;
    unsigned vbus_mv, ibus_ma, vbat_mv;
    int tdie_decic;
};
int lk_sc8551_identify(const struct lk_power_bus *,unsigned *addr_out,unsigned *part_out);
int lk_sc8551_init_safe(const struct lk_power_bus *,unsigned addr);
int lk_sc8551_enable(const struct lk_power_bus *,unsigned addr,int enable);
int lk_sc8551_is_off(const struct lk_power_bus *,unsigned addr);
int lk_sc8551_sample(const struct lk_power_bus *,unsigned addr,struct lk_sc8551_status *);

/* Minimal USB-PD 3.0 Sink + PPS engine over MT6375 TCPCI (I2C 0x4E). */
enum lk_pd_state {
    LK_PD_DETACHED = 0,
    LK_PD_WAIT_SRC_CAP = 1,
    LK_PD_HAVE_CAPS = 2,
    LK_PD_REQUEST_SENT = 3,
    LK_PD_ACCEPTED = 4,
    LK_PD_READY = 5
};
struct lk_pd_sink {
    unsigned state, attached, orientation, spec_rev, tx_msg_id;
    unsigned num_pdos;
    unsigned fixed5v_pos, fixed5v_ma;
    unsigned pps_pos, pps_min_mv, pps_max_mv, pps_max_ma;
    unsigned req_mv, req_ma;
    unsigned contract_pps, contract_ready, pps_rejected;
    lk_u64 last_req_ms, last_rx_ms;
    /* Sticky diagnostics preserved across unplug/replug for post-mortem inspection. */
    unsigned diag_attaches, diag_rx_cnt, diag_rx_hdr;
    unsigned diag_tx_sent, diag_tx_err, diag_tx_ok, diag_tx_fail, diag_tx_disc, diag_hrst, diag_reject;
    unsigned diag_alert_or, diag_fault, diag_role, diag_cc, diag_pwr, diag_sys2, diag_phy8, diag_rx_det;
    unsigned diag_last_pdos, diag_last_pps_pos, diag_last_pps_min, diag_last_pps_max, diag_last_pps_ma;
};
void lk_mt6375_pd_reset(struct lk_pd_sink *);
int lk_mt6375_pd_step(const struct lk_power_bus *,unsigned addr,struct lk_pd_sink *,lk_u64 now_ms);
int lk_mt6375_pd_request_fixed5v(const struct lk_power_bus *,unsigned addr,
    struct lk_pd_sink *,unsigned ma,lk_u64 now_ms);
int lk_mt6375_pd_request_pps(const struct lk_power_bus *,unsigned addr,
    struct lk_pd_sink *,unsigned mv,unsigned ma,lk_u64 now_ms);

struct lk_mtk_i2c {
    void *context;
    lk_u16 (*read16)(void *,unsigned);
    void (*write16)(void *,unsigned,lk_u16);
    unsigned char (*read8)(void *,unsigned);
    void (*write8)(void *,unsigned,unsigned char);
    lk_u64 (*time_us)(void *);
    unsigned stage,status;
    int failed;
    /* Some controllers gate completion status with INTR_MASK. The platform
     * must mask their CPU interrupt before enabling these polling events.
     * Zero preserves the original short/inherited path. */
    unsigned poll_mask,timeout_us;
};
int lk_mtk_i2c_transfer(struct lk_mtk_i2c *,unsigned,const unsigned char *,unsigned,unsigned char *,unsigned);
