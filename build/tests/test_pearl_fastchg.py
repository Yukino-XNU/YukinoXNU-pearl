"""Host unit tests for Pearl SC8551 charge pump, MT6375 TCPC PD/PPS, and buck limits."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
SOURCES = [
    ROOT / 'application/power/mt6375.c',
    ROOT / 'application/power/mt6375_pd.c',
    ROOT / 'application/power/sc8551.c',
]

HARNESS = r'''
#include <lk/power.h>
#include <assert.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>

static unsigned char mt_regs[256];
static unsigned char tcpc_regs[256];
static unsigned char sc_regs[256];
static unsigned char last_tx[32];
static unsigned last_tx_len;
static unsigned tx_count;

static int mock_xfer(void *ctx, unsigned addr, const unsigned char *w, unsigned wl,
    unsigned char *r, unsigned rl)
{
    (void)ctx;
    unsigned char *bank = NULL;
    if (addr == 0x34) bank = mt_regs;
    else if (addr == 0x4e) bank = tcpc_regs;
    else if (addr == 0x66) bank = sc_regs;
    else return -1;

    if (wl >= 1 && rl == 0) {
        unsigned reg = w[0];
        if (addr == 0x4e && reg == 0x10 && wl == 3) {
            /* ALERT is W1C */
            tcpc_regs[0x10] &= (unsigned char)~w[1];
            tcpc_regs[0x11] &= (unsigned char)~w[2];
            return 0;
        }
        if (addr == 0x4e && reg == 0x51) {
            last_tx_len = wl - 1;
            memcpy(last_tx, w + 1, last_tx_len);
        }
        if (addr == 0x4e && reg == 0x50) {
            tx_count++;
        }
        for (unsigned i = 1; i < wl && reg + i - 1 < 256; ++i)
            bank[reg + i - 1] = w[i];
        return 0;
    }
    if (wl == 1 && rl > 0) {
        unsigned reg = w[0];
        for (unsigned i = 0; i < rl && reg + i < 256; ++i)
            r[i] = bank[reg + i];
        return 0;
    }
    return -1;
}

int main(void)
{
    struct lk_power_bus bus = { .context = NULL, .transfer = mock_xfer };

    /* 1. Test SC8551 identify, safe init (protections ON), ADC read, and enable/disable. */
    sc_regs[0x13] = 0x08; /* SC8551 part info */
    unsigned sc_addr = 0, sc_part = 0;
    assert(lk_sc8551_identify(&bus, &sc_addr, &sc_part) == 0);
    assert(sc_addr == 0x66 && sc_part == 0x08);
    assert(lk_sc8551_init_safe(&bus, sc_addr) == 0);
    /* Verify OVP/OCP settings match Pearl live.dts (BAT_OVP/BUS_OCP enabled, BAT_OCP disabled). */
    assert((sc_regs[0x00] & 0x80) == 0 && (sc_regs[0x00] & 0x3F) == 42);
    assert((sc_regs[0x02] & 0x80) == 0x80 && (sc_regs[0x02] & 0x7F) == 60);
    assert((sc_regs[0x08] & 0x80) == 0 && (sc_regs[0x08] & 0x0F) == 10);
    assert((sc_regs[0x0B] & 0x04) == 0x04);
    assert(lk_sc8551_is_off(&bus, sc_addr) == 1);

    /* Mock ADC: VBUS=8400mV (2240 raw = 0x08C0), IBUS=2500mA (1600 raw = 0x0640), VBAT=4000mV (3200 raw = 0x0C80) */
    sc_regs[0x18] = 0x08; sc_regs[0x19] = 0xC0;
    sc_regs[0x16] = 0x06; sc_regs[0x17] = 0x40;
    sc_regs[0x1E] = 0x0C; sc_regs[0x1F] = 0x80;
    sc_regs[0x26] = 0x00; sc_regs[0x27] = 0x46; /* 70 * 5 = 350 decic = 35.0C */
    assert(lk_sc8551_enable(&bus, sc_addr, 1) == 0);
    sc_regs[0x0A] = 0x04; /* CP_SWITCHING */
    assert(lk_sc8551_is_off(&bus, sc_addr) == 0);
    struct lk_sc8551_status st = {0};
    assert(lk_sc8551_sample(&bus, sc_addr, &st) == 0);
    assert(st.chg_enabled == 1 && st.switching == 1 && st.fault_mask == 0);
    assert(st.vbus_mv == 8400 && st.ibus_ma == 2500 && st.vbat_mv == 4000 && st.tdie_decic == 350);
    assert(lk_sc8551_enable(&bus, sc_addr, 0) == 0);
    sc_regs[0x0A] = 0x00;
    assert(lk_sc8551_is_off(&bus, sc_addr) == 1);

    /* 2. Test MT6375 TCPC USB-PD 3.0 Sink + PPS APDO parsing and Request TX. */
    tcpc_regs[0x1A] = 0x0A; /* ROLE_CTRL: CC1=Rd(2), CC2=Rd(2) */
    tcpc_regs[0x1D] = 0x03; /* CC_STATUS: CC1=Rp-3.0A */
    tcpc_regs[0x1E] = 0x04; /* POWER_STATUS: VBUS present */
    struct lk_pd_sink pd = {0};
    lk_mt6375_pd_reset(&pd);
    assert(lk_mt6375_pd_step(&bus, 0x4e, &pd, 1000) == 0);
    assert(pd.attached == 1 && pd.state == LK_PD_WAIT_SRC_CAP && tcpc_regs[0x2F] == 0x21);
    assert(tcpc_regs[0x80] == 0x74 && tcpc_regs[0x90] == 0x03 && (tcpc_regs[0x89] & 0x02) == 0x02);

    /* Inject Source_Capabilities: PDO1 = Fixed 5V/3A, PDO2 = PPS 3.3-11V/3A */
    uint32_t pdo1 = (100U << 10) | 300U; /* 5000mV, 3000mA */
    uint32_t pdo2 = (3U << 30) | (110U << 17) | (33U << 8) | 60U; /* 3300..11000mV, 3000mA */
    uint16_t rx_hdr = (2U << 12) | (2U << 6) | 1U; /* 2 objs, Rev 3.0, Source_Cap */
    tcpc_regs[0x30] = 3 + 8; /* byte_cnt */
    tcpc_regs[0x31] = 0;     /* SOP */
    tcpc_regs[0x32] = rx_hdr & 0xFF; tcpc_regs[0x33] = rx_hdr >> 8;
    memcpy(&tcpc_regs[0x34], &pdo1, 4);
    memcpy(&tcpc_regs[0x38], &pdo2, 4);
    tcpc_regs[0x10] = 0x04;  /* RX_STATUS */
    assert(lk_mt6375_pd_step(&bus, 0x4e, &pd, 1200) == 0);
    assert(pd.state == LK_PD_HAVE_CAPS && pd.fixed5v_pos == 1 && pd.fixed5v_ma == 3000);
    assert(pd.pps_pos == 2 && pd.pps_min_mv == 3300 && pd.pps_max_mv == 11000 && pd.pps_max_ma == 3000);

    /* Request PPS 8400mV / 2500mA */
    assert(lk_mt6375_pd_request_pps(&bus, 0x4e, &pd, 8400, 2500, 1300) == 0);
    assert(pd.state == LK_PD_REQUEST_SENT && pd.req_mv == 8400 && pd.req_ma == 2500 && tx_count == 1);

    /* Inject PS_RDY */
    uint16_t rdy_hdr = (2U << 6) | 6U;
    tcpc_regs[0x30] = 3; tcpc_regs[0x31] = 0;
    tcpc_regs[0x32] = rdy_hdr & 0xFF; tcpc_regs[0x33] = rdy_hdr >> 8;
    tcpc_regs[0x10] = 0x04;
    assert(lk_mt6375_pd_step(&bus, 0x4e, &pd, 1500) == 0);
    assert(pd.state == LK_PD_READY && pd.contract_pps == 1 && pd.contract_ready == 1);

    /* 3. Test MT6375 Pearl buck limits (CV=4380mV, DCP/Rp-3A -> 3000mA input, 2500mA CC). */
    mt_regs[0x00] = 0x70;
    mt_regs[0xE0] = 0x01; /* VBUS ready */
    mt_regs[0x34] = 0x04; /* fast charge */
    mt_regs[0x51] = 0x0F; /* DCP */
    mt_regs[0x20] = 0x03;
    struct lk_battery_sample bs = { .voltage_mv = 3850, .temperature_decic = 290, .typec_current_ma = 3000 };
    const struct lk_charge_limits lim = { 3000, 2500, 1000, 100, 420 };
    assert(lk_mt6375_poll_pearl(&bus, 0x34, &bs, 1, &lim, 4380, 0) == 0);
    assert(bs.charging == 1 && bs.input_limit_ma == 3000 && bs.charge_limit_ma == 2500);
    assert((mt_regs[0x25] & 0x7F) == 48); /* 3900 + 48*10 = 4380 mV */

    printf("ALL_FASTCHG_TESTS_PASS\n");
    return 0;
}
'''


class PearlFastChargeTest(unittest.TestCase):
    def test_sc8551_tcpc_pd_and_mt6375_pearl(self):
        with tempfile.TemporaryDirectory() as directory:
            tmp = Path(directory)
            (tmp / 'harness.c').write_text(HARNESS)
            exe = tmp / 'fastchg_test'
            cmd = [
                os.environ.get('HOST_CC', 'cc'), '-std=c11', '-Wall', '-Wextra', '-Werror',
                '-fsanitize=undefined', '-fno-sanitize-recover=undefined',
                '-I', str(ROOT / 'application/include'),
                *[str(s) for s in SOURCES], str(tmp / 'harness.c'), '-o', str(exe),
            ]
            subprocess.run(cmd, check=True)
            out = subprocess.check_output([str(exe)], text=True, timeout=10)
            self.assertIn('ALL_FASTCHG_TESTS_PASS', out)
