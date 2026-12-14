/* Southchip SC8551 2:1 switched-capacitor charge pump driver.
 * Register map and ADC scaling follow Xiaomi MT6895/MT6896 sc8551.{h,c}.
 * Hardware OVP/OCP protections are kept ENABLED at all times.
 */
#include <lk/power.h>

#define SC8551_REG_BAT_OVP        0x00U
#define SC8551_REG_BAT_OCP        0x02U
#define SC8551_REG_AC_PROTECT     0x05U
#define SC8551_REG_BUS_OVP        0x06U
#define SC8551_REG_BUS_OCP_UCP    0x08U
#define SC8551_REG_CONV_STATE     0x0AU
#define SC8551_REG_CTRL           0x0BU
#define SC8551_REG_CHG_CTRL       0x0CU
#define SC8551_REG_INT_STAT       0x0DU
#define SC8551_REG_INT_FLAG       0x0EU
#define SC8551_REG_FLT_STAT0      0x10U
#define SC8551_REG_FLT_STAT1      0x11U
#define SC8551_REG_PART_INFO      0x13U
#define SC8551_REG_ADC_CTRL       0x14U
#define SC8551_REG_ADC_FN_DIS     0x15U
#define SC8551_REG_ADC_IBUS       0x16U
#define SC8551_REG_ADC_VBUS       0x18U
#define SC8551_REG_ADC_VBAT       0x1EU
#define SC8551_REG_ADC_TDIE       0x26U
#define SC8551_REG_BYPASS         0x31U

#define SC8551_WD_TIMEOUT_DIS_BIT 0x04U
#define SC8551_CHG_EN_BIT         0x80U
#define SC8551_CP_SWITCHING_BIT   0x04U
#define SC8551_ADC_EN_BIT         0x80U

static int
sc_read8(const struct lk_power_bus *b, unsigned addr, unsigned reg, unsigned *out)
{
    unsigned char r = (unsigned char)reg, v = 0;
    if (!b || !b->transfer || b->transfer(b->context, addr, &r, 1, &v, 1))
        return -1;
    *out = v;
    return 0;
}

static int
sc_read16_be(const struct lk_power_bus *b, unsigned addr, unsigned reg, unsigned *out)
{
    unsigned char r = (unsigned char)reg, v[2] = {0, 0};
    if (!b || !b->transfer || b->transfer(b->context, addr, &r, 1, v, 2))
        return -1;
    *out = ((unsigned)v[0] << 8) | (unsigned)v[1];
    return 0;
}

static int
sc_write8(const struct lk_power_bus *b, unsigned addr, unsigned reg, unsigned val)
{
    unsigned char buf[2] = { (unsigned char)reg, (unsigned char)val };
    if (!b || !b->transfer || b->transfer(b->context, addr, buf, 2, 0, 0))
        return -1;
    return 0;
}

static int
sc_update8(const struct lk_power_bus *b, unsigned addr, unsigned reg,
    unsigned mask, unsigned val)
{
    unsigned old = 0, verify = 0;
    if (sc_read8(b, addr, reg, &old))
        return -1;
    unsigned next = (old & ~mask) | (val & mask);
    if (next != old && sc_write8(b, addr, reg, next))
        return -1;
    if (sc_read8(b, addr, reg, &verify) || ((verify ^ next) & mask))
        return -1;
    return 0;
}

int
lk_sc8551_identify(const struct lk_power_bus *b, unsigned *addr_out, unsigned *part_out)
{
    static const unsigned addrs[2] = { 0x66U, 0x65U };
    if (!b || !b->transfer)
        return -1;
    for (unsigned i = 0; i < 2; ++i) {
        unsigned part = 0;
        if (!sc_read8(b, addrs[i], SC8551_REG_PART_INFO, &part) &&
            part != 0x00U && part != 0xFFU) {
            if (addr_out)
                *addr_out = addrs[i];
            if (part_out)
                *part_out = part;
            return 0;
        }
    }
    return -1;
}

int
lk_sc8551_init_safe(const struct lk_power_bus *b, unsigned addr)
{
    /* Force charge pump OFF first before touching protection registers. */
    if (sc_update8(b, addr, SC8551_REG_CHG_CTRL, SC8551_CHG_EN_BIT, 0))
        return -1;

    /* Hardware protection limits (matching Pearl live.dts + Xiaomi sc8551.c):
     * - BAT_OVP: 4550 mV -> (4550 - 3500) / 25 = 42 (0x2A), enabled
     * - BAT_OCP: disabled (bit 7 = 1) since Pearl routes IBAT sensing to BQ28Z610, not SC8551
     * - AC_OVP:  13000 mV -> (13000 - 11000) / 1000 = 2 (0x02)
     * - BUS_OVP: 12000 mV -> (12000 - 6000) / 50 = 120 (0x78)
     * - BUS_OCP: 4500 mA -> (4500 - 1000) / 250 = 14 (0x0E), enabled (matches Pearl live.dts)
     * - Watchdog: disabled (bit 2 = 1 in CTRL_REG, matching Xiaomi sc8551_init_device) */
    if (sc_update8(b, addr, SC8551_REG_BAT_OVP, 0xBFU, 42U) ||
        sc_update8(b, addr, SC8551_REG_BAT_OCP, 0xFFU, 0x80U | 60U) ||
        sc_update8(b, addr, SC8551_REG_AC_PROTECT, 0x07U, 2U) ||
        sc_update8(b, addr, SC8551_REG_BUS_OVP, 0x7FU, 120U) ||
        sc_update8(b, addr, SC8551_REG_BUS_OCP_UCP, 0x8FU, 14U) ||
        sc_update8(b, addr, SC8551_REG_CTRL, SC8551_WD_TIMEOUT_DIS_BIT,
            SC8551_WD_TIMEOUT_DIS_BIT))
        return -1;

    /* Ensure 2:1 charge pump mode (not 1:1 bypass). */
    (void)sc_update8(b, addr, SC8551_REG_BYPASS, 0x01U, 0U);

    /* Enable ADC channels: IBUS, VBUS, VBAT, TDIE; disable unused VAC/VOUT/IBAT. */
    if (sc_update8(b, addr, SC8551_REG_ADC_CTRL, 0x81U, SC8551_ADC_EN_BIT) ||
        sc_write8(b, addr, SC8551_REG_ADC_FN_DIS, 0x68U))
        return -1;

    return 0;
}

int
lk_sc8551_enable(const struct lk_power_bus *b, unsigned addr, int enable)
{
    if (enable) {
        /* Ensure ADC is active whenever charge pump is running. */
        if (sc_update8(b, addr, SC8551_REG_ADC_CTRL, SC8551_ADC_EN_BIT, SC8551_ADC_EN_BIT))
            return -1;
    }
    /* Write CHG_EN without demanding immediate same-us readback: SC8551 runs
     * pin-diag / soft-start asynchronously (caller verifies via lk_sc8551_sample). */
    unsigned old = 0;
    if (sc_read8(b, addr, SC8551_REG_CHG_CTRL, &old))
        return -1;
    unsigned next = (old & ~SC8551_CHG_EN_BIT) | (enable ? SC8551_CHG_EN_BIT : 0U);
    if (next != old && sc_write8(b, addr, SC8551_REG_CHG_CTRL, next))
        return -1;
    return 0;
}

int
lk_sc8551_is_off(const struct lk_power_bus *b, unsigned addr)
{
    unsigned chg = 0, conv = 0;
    if (sc_read8(b, addr, SC8551_REG_CHG_CTRL, &chg) ||
        sc_read8(b, addr, SC8551_REG_CONV_STATE, &conv))
        return 0;
    return ((chg & SC8551_CHG_EN_BIT) == 0U) && ((conv & SC8551_CP_SWITCHING_BIT) == 0U);
}

int
lk_sc8551_sample(const struct lk_power_bus *b, unsigned addr, struct lk_sc8551_status *out)
{
    unsigned chg = 0, conv = 0, int_stat = 0, flt0 = 0, flt1 = 0, raw = 0;
    if (!out)
        return -1;
    if (sc_read8(b, addr, SC8551_REG_CHG_CTRL, &chg) ||
        sc_read8(b, addr, SC8551_REG_CONV_STATE, &conv) ||
        sc_read8(b, addr, SC8551_REG_INT_STAT, &int_stat))
        return -1;
    (void)sc_read8(b, addr, SC8551_REG_FLT_STAT0, &flt0);
    (void)sc_read8(b, addr, SC8551_REG_FLT_STAT1, &flt1);

    out->present = 1;
    out->addr = addr;
    out->chg_enabled = (chg & SC8551_CHG_EN_BIT) != 0U;
    out->switching = (conv & SC8551_CP_SWITCHING_BIT) != 0U;
    out->conv_state = conv;
    out->flt_stat0 = flt0;
    out->flt_stat1 = flt1;
    /* 0x0A (CONV_STATE): TSHUT_FLAG|TSHUT_STAT|SS_TIMEOUT|CONV_OCP|PIN_DIAG_FAIL (0xCB).
     * 0x10 (FLT_STAT0): BAT_OVP_STAT|BAT_OCP_STAT|BUS_OVP_STAT|BUS_OCP_STAT (0xF0).
     * Do NOT mask 0x0D (INT_STAT): its upper nibble holds non-fatal ALM bits
     * (whose reset BUS_OCP_ALM default is ~2.5A) rather than hardware faults. */
    (void)int_stat;
    out->fault_mask = (conv & 0xCBU) | (flt0 & 0xF0U);

    if (!sc_read16_be(b, addr, SC8551_REG_ADC_VBUS, &raw))
        out->vbus_mv = ((raw & 0x0FFFU) * 375U) / 100U;
    if (!sc_read16_be(b, addr, SC8551_REG_ADC_IBUS, &raw))
        out->ibus_ma = ((raw & 0x0FFFU) * 15625U) / 10000U;
    if (!sc_read16_be(b, addr, SC8551_REG_ADC_VBAT, &raw))
        out->vbat_mv = ((raw & 0x0FFFU) * 125U) / 100U;
    if (!sc_read16_be(b, addr, SC8551_REG_ADC_TDIE, &raw)) {
        unsigned mag = raw & 0x01FFU;
        int decic = (int)(mag * 5U);
        out->tdie_decic = (raw & 0x8000U) ? -decic : decic;
    }
    return 0;
}
