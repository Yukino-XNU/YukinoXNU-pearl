/* Minimal USB-PD 3.0 Sink + PPS engine over MT6375 TCPCI v1.0 (I2C 0x4E).
 * Register map matches USB-IF TCPCI 1.0 and Xiaomi tcpc_mt6375.c.
 */
#include <lk/power.h>

#define TCPC_REG_ALERT          0x10U
#define TCPC_REG_ALERT_MASK     0x12U
#define TCPC_REG_TCPC_CTRL      0x19U
#define TCPC_REG_ROLE_CTRL      0x1AU
#define TCPC_REG_POWER_CTRL     0x1CU
#define TCPC_REG_CC_STATUS      0x1DU
#define TCPC_REG_POWER_STATUS   0x1EU
#define TCPC_REG_FAULT_STATUS   0x1FU
#define TCPC_REG_MSG_HDR_INFO   0x2EU
#define TCPC_REG_RX_DETECT      0x2FU
#define TCPC_REG_RX_BYTE_CNT    0x30U
#define TCPC_REG_RX_DATA        0x34U
#define TCPC_REG_TRANSMIT       0x50U
#define TCPC_REG_TX_BYTE_CNT    0x51U

/* MT6375 vendor TCPC PHY / SYSCTRL registers (from Xiaomi tcpc_mt6375.c) */
#define MT6375_REG_PHYCTRL1     0x80U
#define MT6375_REG_PHYCTRL2     0x81U
#define MT6375_REG_PHYCTRL3     0x82U
#define MT6375_REG_PHYCTRL7     0x86U
#define MT6375_REG_PHYCTRL8     0x89U
#define MT6375_REG_SYSCTRL1     0x8FU
#define MT6375_REG_SYSCTRL2     0x90U
#define MT6375_REG_PHYCTRL9     0xACU
#define MT6375_MSK_PRLRSTB      0x02U
#define MT6375_MSK_BMCIOOSC_EN  0x01U
#define MT6375_MSK_VBUSDET_EN   0x02U

#define TCPC_ALERT_CC_STATUS    0x0001U
#define TCPC_ALERT_POWER_STATUS 0x0002U
#define TCPC_ALERT_RX_STATUS    0x0004U
#define TCPC_ALERT_RX_HARD_RST  0x0008U
#define TCPC_ALERT_TX_FAILED    0x0010U
#define TCPC_ALERT_TX_DISCARDED 0x0020U
#define TCPC_ALERT_TX_SUCCESS   0x0040U
#define TCPC_ALERT_RX_OVERFLOW  0x0400U

/* PD Control Message Types */
#define PD_CTRL_ACCEPT          0x03U
#define PD_CTRL_REJECT          0x04U
#define PD_CTRL_PS_RDY          0x06U
#define PD_CTRL_GET_SOURCE_CAP  0x07U
#define PD_CTRL_SOFT_RESET      0x0DU

/* PD Data Message Types */
#define PD_DATA_SOURCE_CAP      0x01U
#define PD_DATA_REQUEST         0x02U

static int
tcpc_r8(const struct lk_power_bus *b, unsigned a, unsigned reg, unsigned *v)
{
    unsigned char r = (unsigned char)reg, d = 0;
    if (!b || !b->transfer || b->transfer(b->context, a, &r, 1, &d, 1))
        return -1;
    *v = d;
    return 0;
}

static int
tcpc_r16(const struct lk_power_bus *b, unsigned a, unsigned reg, unsigned *v)
{
    unsigned char r = (unsigned char)reg, d[2] = {0, 0};
    if (!b || !b->transfer || b->transfer(b->context, a, &r, 1, d, 2))
        return -1;
    *v = (unsigned)d[0] | ((unsigned)d[1] << 8);
    return 0;
}

static int
tcpc_w8(const struct lk_power_bus *b, unsigned a, unsigned reg, unsigned v)
{
    unsigned char d[2] = { (unsigned char)reg, (unsigned char)v };
    if (!b || !b->transfer || b->transfer(b->context, a, d, 2, 0, 0))
        return -1;
    return 0;
}

static int
tcpc_w16(const struct lk_power_bus *b, unsigned a, unsigned reg, unsigned v)
{
    unsigned char d[3] = { (unsigned char)reg, (unsigned char)(v & 0xFFU), (unsigned char)(v >> 8) };
    if (!b || !b->transfer || b->transfer(b->context, a, d, 3, 0, 0))
        return -1;
    return 0;
}

static int
tcpc_tx_msg(const struct lk_power_bus *b, unsigned a, struct lk_pd_sink *pd,
    unsigned msg_type, unsigned num_objs, const lk_u32 *objs)
{
    unsigned spec_rev = pd->spec_rev ? pd->spec_rev : 2U; /* 2 = PD 3.0, 1 = PD 2.0 */
    unsigned hdr = (msg_type & 0x1FU) |
        ((spec_rev & 3U) << 6) |
        ((pd->tx_msg_id & 7U) << 9) |
        ((num_objs & 7U) << 12);
    unsigned char buf[2 + 2 + 28];
    unsigned packet_cnt = 2U + num_objs * 4U;
    buf[0] = (unsigned char)TCPC_REG_TX_BYTE_CNT;
    buf[1] = (unsigned char)packet_cnt;
    buf[2] = (unsigned char)(hdr & 0xFFU);
    buf[3] = (unsigned char)((hdr >> 8) & 0xFFU);
    for (unsigned i = 0; i < num_objs && i < 7U; ++i) {
        buf[4U + i * 4U + 0U] = (unsigned char)(objs[i] & 0xFFU);
        buf[4U + i * 4U + 1U] = (unsigned char)((objs[i] >> 8) & 0xFFU);
        buf[4U + i * 4U + 2U] = (unsigned char)((objs[i] >> 16) & 0xFFU);
        buf[4U + i * 4U + 3U] = (unsigned char)((objs[i] >> 24) & 0xFFU);
    }
    if (b->transfer(b->context, a, buf, 2U + packet_cnt, 0, 0)) {
        pd->diag_tx_err++;
        return -1;
    }
    /* Retry count = 3 (PD 2.0) or 2 (PD 3.0), SOP = 0. */
    unsigned retry = (spec_rev >= 2U) ? 2U : 3U;
    if (tcpc_w8(b, a, TCPC_REG_TRANSMIT, (retry << 4) | 0U)) {
        pd->diag_tx_err++;
        return -1;
    }
    pd->diag_tx_sent++;
    pd->tx_msg_id = (pd->tx_msg_id + 1U) & 7U;
    return 0;
}

void
lk_mt6375_pd_reset(struct lk_pd_sink *pd)
{
    if (!pd)
        return;
    pd->state = LK_PD_DETACHED;
    pd->attached = 0;
    pd->orientation = 0;
    pd->spec_rev = 2;
    pd->tx_msg_id = 0;
    pd->num_pdos = 0;
    pd->fixed5v_pos = 0;
    pd->fixed5v_ma = 0;
    pd->pps_pos = 0;
    pd->pps_min_mv = 0;
    pd->pps_max_mv = 0;
    pd->pps_max_ma = 0;
    pd->req_mv = 0;
    pd->req_ma = 0;
    pd->contract_pps = 0;
    pd->contract_ready = 0;
    pd->pps_rejected = 0;
    pd->last_req_ms = 0;
    pd->last_rx_ms = 0;
}

static void
pd_parse_source_caps(struct lk_pd_sink *pd, unsigned num_objs, const lk_u32 *objs)
{
    pd->num_pdos = num_objs;
    pd->fixed5v_pos = 0;
    pd->fixed5v_ma = 0;
    pd->pps_pos = 0;
    pd->pps_min_mv = 0;
    pd->pps_max_mv = 0;
    pd->pps_max_ma = 0;

    for (unsigned i = 0; i < num_objs && i < 7U; ++i) {
        lk_u32 pdo = objs[i];
        unsigned type = (pdo >> 30) & 3U;
        if (type == 0U) {
            /* Fixed Supply PDO */
            unsigned mv = ((pdo >> 10) & 0x3FFU) * 50U;
            unsigned ma = (pdo & 0x3FFU) * 10U;
            if (mv >= 4750U && mv <= 5250U && !pd->fixed5v_pos) {
                pd->fixed5v_pos = i + 1U;
                pd->fixed5v_ma = ma;
            }
        } else if (type == 3U && ((pdo >> 28) & 3U) == 0U) {
            /* Augmented PDO: Programmable Power Supply (PPS) */
            unsigned min_mv = ((pdo >> 8) & 0xFFU) * 100U;
            unsigned max_mv = ((pdo >> 17) & 0xFFU) * 100U;
            unsigned max_ma = (pdo & 0x7FU) * 50U;
            /* Prefer a PPS APDO covering 2:1 charge pump window (8.0V..10.5V) with highest current. */
            if (min_mv <= 8000U && max_mv >= 9400U && max_ma >= 2000U) {
                if (!pd->pps_pos || max_ma > pd->pps_max_ma) {
                    pd->pps_pos = i + 1U;
                    pd->pps_min_mv = min_mv;
                    pd->pps_max_mv = max_mv;
                    pd->pps_max_ma = max_ma;
                }
            }
        }
    }
    pd->diag_last_pdos = pd->num_pdos;
    pd->diag_last_pps_pos = pd->pps_pos;
    pd->diag_last_pps_min = pd->pps_min_mv;
    pd->diag_last_pps_max = pd->pps_max_mv;
    pd->diag_last_pps_ma = pd->pps_max_ma;
}

int
lk_mt6375_pd_request_fixed5v(const struct lk_power_bus *b, unsigned a,
    struct lk_pd_sink *pd, unsigned ma, lk_u64 now_ms)
{
    if (!pd || !pd->attached || !pd->fixed5v_pos)
        return -1;
    if (ma > pd->fixed5v_ma)
        ma = pd->fixed5v_ma;
    if (ma > 3000U)
        ma = 3000U;
    if (ma < 500U)
        ma = 500U;
    unsigned cur10 = ma / 10U;
    /* Fixed RDO: Object Pos [30:28], No USB Suspend [24], Op Current [19:10], Max Current [9:0] */
    lk_u32 rdo = ((lk_u32)pd->fixed5v_pos << 28) | (1U << 24) |
        ((cur10 & 0x3FFU) << 10) | (cur10 & 0x3FFU);
    if (tcpc_tx_msg(b, a, pd, PD_DATA_REQUEST, 1U, &rdo))
        return -1;
    pd->req_mv = 5000U;
    pd->req_ma = ma;
    pd->contract_pps = 0;
    pd->contract_ready = 0;
    pd->state = LK_PD_REQUEST_SENT;
    pd->last_req_ms = now_ms;
    return 0;
}

int
lk_mt6375_pd_request_pps(const struct lk_power_bus *b, unsigned a,
    struct lk_pd_sink *pd, unsigned mv, unsigned ma, lk_u64 now_ms)
{
    if (!pd || !pd->attached || !pd->pps_pos)
        return -1;
    if (mv < pd->pps_min_mv)
        mv = pd->pps_min_mv;
    if (mv > pd->pps_max_mv)
        mv = pd->pps_max_mv;
    if (ma > pd->pps_max_ma)
        ma = pd->pps_max_ma;
    if (ma > 3000U)
        ma = 3000U;
    if (ma < 1000U)
        ma = 1000U;
    unsigned v20 = mv / 20U;
    unsigned i50 = ma / 50U;
    /* PPS RDO: Object Pos [30:28], No USB Suspend [24], Voltage 20mV [19:9], Current 50mA [6:0] */
    lk_u32 rdo = ((lk_u32)pd->pps_pos << 28) | (1U << 24) |
        ((v20 & 0x7FFU) << 9) | (i50 & 0x7FU);
    if (tcpc_tx_msg(b, a, pd, PD_DATA_REQUEST, 1U, &rdo))
        return -1;
    pd->req_mv = v20 * 20U;
    pd->req_ma = i50 * 50U;
    pd->contract_pps = 1;
    pd->contract_ready = 0;
    pd->state = LK_PD_REQUEST_SENT;
    pd->last_req_ms = now_ms;
    return 0;
}

int
lk_mt6375_pd_step(const struct lk_power_bus *b, unsigned a,
    struct lk_pd_sink *pd, lk_u64 now_ms)
{
    unsigned cc = 0, pwr = 0, role = 0, alert = 0;
    if (!b || !b->transfer || !pd)
        return -1;

    if (tcpc_r8(b, a, TCPC_REG_ROLE_CTRL, &role) ||
        tcpc_r8(b, a, TCPC_REG_CC_STATUS, &cc) ||
        tcpc_r8(b, a, TCPC_REG_POWER_STATUS, &pwr))
        return -1;

    /* Check valid Sink attachment (VBUS present, not sourcing, single active CC with Rd). */
    int vbus_ok = ((pwr & 0x04U) != 0U) && ((pwr & 0x50U) == 0U);
    unsigned c1 = cc & 3U, c2 = (cc >> 2) & 3U;
    int cc_ok = vbus_ok && !(cc & 0x20U) && ((!c1) != (!c2));
    if (cc_ok) {
        unsigned term = c1 ? (role & 3U) : ((role >> 2) & 3U);
        if (role & 0x40U) {
            if (!(cc & 0x10U))
                cc_ok = 0;
        } else if (term != 2U) {
            cc_ok = 0;
        }
    }

    if (!cc_ok) {
        if (pd->attached) {
            (void)tcpc_w8(b, a, TCPC_REG_RX_DETECT, 0x00U);
            lk_mt6375_pd_reset(pd);
        }
        return 0;
    }

    if (!pd->attached) {
        lk_mt6375_pd_reset(pd);
        pd->attached = 1;
        pd->diag_attaches++;
        pd->orientation = c2 ? 1U : 0U;
        pd->state = LK_PD_WAIT_SRC_CAP;
        pd->last_rx_ms = now_ms;
        /* Wake MT6375 BMC PD PHY out of low-power mode and load vendor PHY timings. */
        unsigned sys1 = 0, phy8 = 0, sys2_rb = 0, fault = 0, rxdet_rb = 0, pctrl = 0;
        if (!tcpc_r8(b, a, TCPC_REG_FAULT_STATUS, &fault)) {
            pd->diag_fault |= fault;
            if (fault)
                (void)tcpc_w8(b, a, TCPC_REG_FAULT_STATUS, fault);
        }
        if (!tcpc_r8(b, a, MT6375_REG_SYSCTRL1, &sys1))
            (void)tcpc_w8(b, a, MT6375_REG_SYSCTRL1, sys1 | 0x80U | 0x20U | 0x08U);
        if (!tcpc_r8(b, a, TCPC_REG_POWER_CTRL, &pctrl))
            (void)tcpc_w8(b, a, TCPC_REG_POWER_CTRL, pctrl & ~0x08U);
        (void)tcpc_w8(b, a, MT6375_REG_PHYCTRL1, 0x74U);
        (void)tcpc_w8(b, a, MT6375_REG_PHYCTRL2, 0x3AU);
        (void)tcpc_w8(b, a, MT6375_REG_PHYCTRL3, 0x82U);
        (void)tcpc_w8(b, a, MT6375_REG_PHYCTRL7, 0x36U);
        (void)tcpc_w8(b, a, MT6375_REG_PHYCTRL9, 0x3CU);
        /* Exit low-power mode (clear LPWR_EN bit 3) and enable BMC IO oscillator + VBUS detect. */
        (void)tcpc_w8(b, a, MT6375_REG_SYSCTRL2,
            MT6375_MSK_BMCIOOSC_EN | MT6375_MSK_VBUSDET_EN);
        if (!tcpc_r8(b, a, MT6375_REG_SYSCTRL2, &sys2_rb))
            pd->diag_sys2 = sys2_rb;
        /* Protocol layer reset (PRLRSTB low -> high) so RX/TX FIFOs start clean. */
        if (!tcpc_r8(b, a, MT6375_REG_PHYCTRL8, &phy8)) {
            (void)tcpc_w8(b, a, MT6375_REG_PHYCTRL8, phy8 & ~MT6375_MSK_PRLRSTB);
            for (unsigned d = 0; d < 4U; ++d)
                (void)tcpc_r8(b, a, MT6375_REG_PHYCTRL8, &sys1);
            (void)tcpc_w8(b, a, MT6375_REG_PHYCTRL8, phy8 | MT6375_MSK_PRLRSTB);
            if (!tcpc_r8(b, a, MT6375_REG_PHYCTRL8, &sys1))
                pd->diag_phy8 = sys1;
        }
        /* Program CC polarity, Sink/UFP header (PD 2.0 default per MTK TCPCI, upgraded on PD 3.0 RX). */
        unsigned ctrl = 0;
        if (!tcpc_r8(b, a, TCPC_REG_TCPC_CTRL, &ctrl)) {
            ctrl = (ctrl & ~1U) | (pd->orientation & 1U);
            (void)tcpc_w8(b, a, TCPC_REG_TCPC_CTRL, ctrl);
        }
        (void)tcpc_w8(b, a, TCPC_REG_MSG_HDR_INFO, 0x02U); /* Sink, UFP, Rev 2.0 */
        (void)tcpc_w16(b, a, TCPC_REG_ALERT_MASK,
            TCPC_ALERT_CC_STATUS | TCPC_ALERT_POWER_STATUS |
            TCPC_ALERT_RX_STATUS | TCPC_ALERT_RX_HARD_RST |
            TCPC_ALERT_TX_FAILED | TCPC_ALERT_TX_DISCARDED |
            TCPC_ALERT_TX_SUCCESS | TCPC_ALERT_RX_OVERFLOW);
        (void)tcpc_w16(b, a, TCPC_REG_ALERT, 0xFFFFU);
        (void)tcpc_w8(b, a, TCPC_REG_RX_DETECT, 0x21U);   /* SOP + HardReset */
        if (!tcpc_r8(b, a, TCPC_REG_RX_DETECT, &rxdet_rb))
            pd->diag_rx_det = rxdet_rb;
    }

    if ((c1 == 3U || c2 == 3U) || pd->diag_cc == 0U) {
        pd->diag_role = role;
        pd->diag_cc = cc;
        pd->diag_pwr = pwr;
    }

    if (tcpc_r16(b, a, TCPC_REG_ALERT, &alert))
        return -1;
    pd->diag_alert_or |= alert;

    if (alert & TCPC_ALERT_RX_HARD_RST) {
        (void)tcpc_w16(b, a, TCPC_REG_ALERT, TCPC_ALERT_RX_HARD_RST);
        pd->diag_hrst++;
        pd->tx_msg_id = 0;
        pd->contract_pps = 0;
        pd->contract_ready = 0;
        pd->state = LK_PD_WAIT_SRC_CAP;
        pd->last_rx_ms = now_ms;
    }

    if (alert & (TCPC_ALERT_RX_STATUS | TCPC_ALERT_RX_OVERFLOW)) {
        unsigned char reg = (unsigned char)TCPC_REG_RX_BYTE_CNT;
        unsigned char hdr4[4] = {0, 0, 0, 0};
        if (!b->transfer(b->context, a, &reg, 1, hdr4, 4)) {
            unsigned cnt = hdr4[0];
            unsigned frame = hdr4[1];
            unsigned msg_hdr = (unsigned)hdr4[2] | ((unsigned)hdr4[3] << 8);
            unsigned msg_type = msg_hdr & 0x1FU;
            unsigned num_objs = (msg_hdr >> 12) & 7U;
            unsigned rev = (msg_hdr >> 6) & 3U;
            lk_u32 objs[7] = {0};

            if (cnt > 3U && num_objs > 0U) {
                /* Read 4 bytes per PDO so every I2C transfer stays <= 16 bytes (MTK PIO limit). */
                for (unsigned i = 0; i < num_objs && i < 7U && (3U + (i + 1U) * 4U) <= cnt; ++i) {
                    unsigned char dreg = (unsigned char)(TCPC_REG_RX_DATA + i * 4U);
                    unsigned char dbuf[4] = {0, 0, 0, 0};
                    if (!b->transfer(b->context, a, &dreg, 1, dbuf, 4)) {
                        objs[i] = (lk_u32)dbuf[0] |
                            ((lk_u32)dbuf[1] << 8) |
                            ((lk_u32)dbuf[2] << 16) |
                            ((lk_u32)dbuf[3] << 24);
                    }
                }
            }

            if (frame == 0U) { /* SOP */
                pd->last_rx_ms = now_ms;
                pd->diag_rx_cnt++;
                pd->diag_rx_hdr = msg_hdr;
                if (rev <= 2U) {
                    pd->spec_rev = rev;
                    (void)tcpc_w8(b, a, TCPC_REG_MSG_HDR_INFO, (rev & 3U) << 1);
                }
                if (num_objs > 0U && msg_type == PD_DATA_SOURCE_CAP) {
                    pd_parse_source_caps(pd, num_objs, objs);
                    pd->state = LK_PD_HAVE_CAPS;
                } else if (num_objs == 0U) {
                    if (msg_type == PD_CTRL_ACCEPT) {
                        pd->state = LK_PD_ACCEPTED;
                    } else if (msg_type == PD_CTRL_PS_RDY) {
                        pd->state = LK_PD_READY;
                        pd->contract_ready = 1;
                    } else if (msg_type == PD_CTRL_REJECT) {
                        pd->diag_reject++;
                        if (pd->contract_pps)
                            pd->pps_rejected = 1;
                        pd->contract_pps = 0;
                        pd->contract_ready = 0;
                        pd->state = LK_PD_HAVE_CAPS;
                    } else if (msg_type == PD_CTRL_SOFT_RESET) {
                        pd->tx_msg_id = 0;
                        (void)tcpc_tx_msg(b, a, pd, PD_CTRL_ACCEPT, 0U, 0);
                        pd->contract_pps = 0;
                        pd->contract_ready = 0;
                        pd->state = LK_PD_WAIT_SRC_CAP;
                    }
                }
            }
        }
        (void)tcpc_w16(b, a, TCPC_REG_ALERT,
            TCPC_ALERT_RX_STATUS | TCPC_ALERT_RX_OVERFLOW);
    }

    if (alert & (TCPC_ALERT_TX_SUCCESS | TCPC_ALERT_TX_FAILED | TCPC_ALERT_TX_DISCARDED)) {
        if (alert & TCPC_ALERT_TX_SUCCESS) pd->diag_tx_ok++;
        if (alert & TCPC_ALERT_TX_FAILED) pd->diag_tx_fail++;
        if (alert & TCPC_ALERT_TX_DISCARDED) pd->diag_tx_disc++;
        (void)tcpc_w16(b, a, TCPC_REG_ALERT,
            TCPC_ALERT_TX_SUCCESS | TCPC_ALERT_TX_FAILED | TCPC_ALERT_TX_DISCARDED);
    }

    /* If attached and no Source_Cap arrived within 400ms, proactively ask every 1.5s. */
    if (pd->state == LK_PD_WAIT_SRC_CAP && now_ms > pd->last_rx_ms + 400U &&
        (pd->last_req_ms == 0U || now_ms > pd->last_req_ms + 1500U)) {
        (void)tcpc_tx_msg(b, a, pd, PD_CTRL_GET_SOURCE_CAP, 0U, 0);
        pd->last_req_ms = now_ms;
    }

    return 0;
}
