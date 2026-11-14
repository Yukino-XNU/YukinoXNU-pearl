/* SPDX-License-Identifier: MIT */
#include <lk/pearl_audio_probe.h>

/* Register contract: sound/soc/codecs/tfa98xx/src/tfa98xx.c
 *   regmap_config { reg_bits = 8, val_bits = 16 } -> one address byte then a
 *   big-endian 16-bit value; probe reads 0x03 and expects (value & 0xff) to
 *   be one of the documented revisions: 0x73 (TFA9873, this board) or 0x74
 *   (TFA9874, the DT compatible name).
 * tfa98xx_ext_reset: drive reset_polarity (default HIGH) for 10 ms, then the
 *   inverse for 10 ms before the first register read. The polarity is a board
 *   property, so both orders are tried and the readable one is reported.
 * Clock gate contract (i2c-mt65xx/clk-mt6895-peri): a set status bit means
 *   gated; the CLR alias clears only that owned gate. */

static int read_reg(const struct pearl_audio_io *io, lk_u32 address,
                    lk_u32 *value)
{
    if (!io->read32(io->context, address, value) && *value != 0xffffffffU)
        return 0;
    return -1;
}

static int clock_read(const struct pearl_audio_io *io, lk_u32 offset,
                      lk_u32 *value)
{
    return read_reg(io, PEARL_AUDIO_CLOCK_BASE + offset, value);
}

static int clock_write(const struct pearl_audio_io *io, lk_u32 offset,
                       lk_u32 value)
{
    return io->write32(io->context, PEARL_AUDIO_CLOCK_BASE + offset, value);
}

static int tfa_id(const struct pearl_audio_io *io, unsigned address,
                  lk_u32 *id)
{
    const unsigned char reg = PEARL_AUDIO_TFA_ID_REG;
    unsigned char value[2];
    if (io->transfer(io->context, address, &reg, 1, value, 2))
        return -1;
    *id = ((lk_u32)value[0] << 8) | value[1];
    return 0;
}

static unsigned revision(lk_u32 id)
{
    return id & 0xffU;
}

static unsigned revision_valid(unsigned rev)
{
    return rev == PEARL_AUDIO_TFA9873_REV || rev == PEARL_AUDIO_TFA9874_REV;
}

struct trial {
    lk_u32 left, right;
    int left_error, right_error;
    unsigned left_valid, right_valid;
};

static unsigned trial_score(const struct trial *t)
{
    return t->left_valid + t->right_valid;
}

int pearl_audio_probe(const struct lk_gpio_io *gpio,
                      const struct pearl_audio_io *io,
                      struct pearl_audio_report *report)
{
    if (!gpio || !gpio->read32 || !gpio->write32 || !io || !io->read32 ||
        !io->write32 || !io->transfer || !io->delay_us || !report)
        return -1;
    *report = (struct pearl_audio_report){0};

    if (clock_read(io, PEARL_AUDIO_CLOCK_STATUS, &report->clock_before)) {
        report->clock_error = -1;
        return -1;
    }
    report->clock_snapshot_valid = 1;
    if (report->clock_before & PEARL_AUDIO_CLOCK_GATE) {
        if (clock_write(io, PEARL_AUDIO_CLOCK_CLEAR, PEARL_AUDIO_CLOCK_GATE)) {
            report->clock_error = -1;
            return -1;
        }
        report->clock_enabled = 1;
        io->delay_us(io->context, 1000);
    }
    if (clock_read(io, PEARL_AUDIO_CLOCK_STATUS, &report->clock_after) ||
        (report->clock_after & PEARL_AUDIO_CLOCK_GATE)) {
        report->clock_error = -1;
        return -1;
    }

    unsigned before_valid =
        lk_mtk_gpio_snapshot(gpio, PEARL_AUDIO_RESET_PIN,
                             &report->reset_before) == 0;
    report->reset_snapshot_valid = before_valid;

    struct trial trial[2] = {{0}};
    unsigned attempt;
    for (attempt = 0; attempt < 2; ++attempt) {
        /* Vendor default is assert HIGH, deassert LOW. Swap on retry. */
        unsigned assert_level = attempt == 0;
        struct trial *t = &trial[attempt];
        if (lk_mtk_gpio_output(gpio, PEARL_AUDIO_RESET_PIN, assert_level)) {
            report->reset_error = -1;
            break;
        }
        io->delay_us(io->context, PEARL_AUDIO_RESET_DELAY_US);
        if (lk_mtk_gpio_output(gpio, PEARL_AUDIO_RESET_PIN, !assert_level)) {
            report->reset_error = -1;
            break;
        }
        io->delay_us(io->context, PEARL_AUDIO_RESET_DELAY_US);
        t->left_error = tfa_id(io, PEARL_AUDIO_TFA_LEFT, &t->left);
        t->right_error = tfa_id(io, PEARL_AUDIO_TFA_RIGHT, &t->right);
        t->left_valid = !t->left_error && revision_valid(revision(t->left));
        t->right_valid = !t->right_error && revision_valid(revision(t->right));
        if (t->left_valid && t->right_valid)
            break;
    }
    if (report->reset_error)
        return -1;

    /* attempts counts started reset cycles; attempt==2 only after a full run. */
    unsigned trials = attempt < 2 ? attempt + 1 : 2;
    /* Prefer the vendor polarity on a tie. */
    const struct trial *best = &trial[0];
    if (trials == 2 && trial_score(&trial[1]) > trial_score(&trial[0]))
        best = &trial[1];
    report->attempts = trials;
    report->left_id = best->left;
    report->right_id = best->right;
    report->left_error = best->left_error;
    report->right_error = best->right_error;
    report->left_valid = best->left_valid;
    report->right_valid = best->right_valid;

    if (!report->left_valid && !report->right_valid) {
        if (before_valid)
            (void)lk_mtk_gpio_restore(gpio, &report->reset_before);
    } else if (best == &trial[0] && trials == 2) {
        /* The retry moved the shared reset line; put it back at the deassert
         * level belonging to the polarity that identified the amplifier. */
        if (lk_mtk_gpio_output(gpio, PEARL_AUDIO_RESET_PIN, 0)) {
            report->reset_error = -1;
            return -1;
        }
    }
    report->reset_snapshot_valid = before_valid &&
        lk_mtk_gpio_snapshot(gpio, PEARL_AUDIO_RESET_PIN,
                             &report->reset_after) == 0;

    return report->left_valid && report->right_valid ? 0 : 1;
}

int pearl_audio_prereq(const struct lk_gpio_io *gpio,
                       const struct pearl_audio_io *io,
                       struct pearl_audio_report *report)
{
    if (!gpio || !gpio->read32 || !io || !io->read32 || !report)
        return -1;
    report->prereq_error = 0;
    report->pd_status = report->pd_ack = report->pd_power_bits = 0;
    report->pd_sram_pdn = report->pd_sram_ack = 0;
    report->afe_gate0 = report->afe_gate1 = report->afe_gate2 = 0;
    report->afe_i2s3 = 0;
    report->afe_valid = 0;
    report->i2s3_pins_on = 0;
    for (unsigned i = 0; i < PEARL_AUDIO_I2S3_PINS; ++i)
        report->i2s3_mode[i] = 0;
    if (read_reg(io, PEARL_AUDIO_SPM_BASE + PEARL_AUDIO_PD_OFFSET,
                 &report->pd_status)) {
        report->prereq_error = -1;
        return -1;
    }
    report->pd_ack = (report->pd_status & PEARL_AUDIO_PD_ACK_MASK) >> 30;
    report->pd_power_bits = report->pd_status & 0x1fU;
    report->pd_sram_pdn = !!(report->pd_status & PEARL_AUDIO_PD_SRAM_PDN);
    report->pd_sram_ack = !!(report->pd_status & PEARL_AUDIO_PD_SRAM_ACK);

    /* aud_gpio_i2s3_on: GPIO21/22/24, function 1. */
    const unsigned pins[PEARL_AUDIO_I2S3_PINS] = {21, 22, 24};
    report->i2s3_pins_on = 1;
    for (unsigned i = 0; i < PEARL_AUDIO_I2S3_PINS; ++i) {
        lk_u32 value = gpio->read32(gpio->context,
                                    0x300U + pins[i] / 8U * 16U);
        if (value == 0xffffffffU) {
            report->i2s3_mode[i] = 0xffffffffU;
            report->i2s3_pins_on = 0;
            continue;
        }
        report->i2s3_mode[i] =
            (value >> ((pins[i] % 8U) * 4U)) & 7U;
        if (report->i2s3_mode[i] != 1U)
            report->i2s3_pins_on = 0;
    }

    /* Never touch AFE MMIO while its power domain is off. */
    if (report->pd_ack != 3U)
        return 0;
    if (read_reg(io, PEARL_AUDIO_AFE_BASE + 0x0, &report->afe_gate0) ||
        read_reg(io, PEARL_AUDIO_AFE_BASE + 0x4, &report->afe_gate1) ||
        read_reg(io, PEARL_AUDIO_AFE_BASE + 0x8, &report->afe_gate2) ||
        read_reg(io, PEARL_AUDIO_AFE_BASE + PEARL_AUDIO_AFE_I2S3_CON,
                 &report->afe_i2s3)) {
        report->prereq_error = -1;
        return -1;
    }
    report->afe_valid = 1;
    return 0;
}

/* ---- Speaker stage (see pearl_audio_probe.h) ------------------------------
 * Register values are the ones the working xaga port programs on the same
 * MT6895 AFE and the same TFA9873 rev 0x0b73 amplifiers. */

const struct pearl_audio_reg pearl_audio_afe_sequence[] = {
    {0x000cU, 0x60000004U}, /* AUDIO_TOP_CON3 */
    {0x0010U, 0x00000001U}, /* AFE_DAC_CON0: AFE_ON */
    {0x0020U, 0x00000020U},
    {0x0024U, 0x00000040U},
    {0x0038U, 0x08000000U},
    {0x0040U, 0x00000a0bU}, /* I2S3_CON: enable, 32-bit, I2S, 48 kHz */
    {0x0048U, 0xffffffffU},
    {0x004cU, 0x0a313020U}, /* DL1_CON0 */
    {0x0050U, 0x00000000U}, /* DL1_BASE_MSB */
    {0x0054U, PEARL_AUDIO_AFE_SRAM},
    {0x0060U, 0x00000000U}, /* DL1_END_MSB */
    {0x0064U, PEARL_AUDIO_AFE_SRAM + PEARL_AUDIO_AFE_SRAM_BYTES - 1U},
    {0x0200U, 0x00000000U},
    {0x02ecU, 0x00010001U},
    {0x0310U, 0x10000139U},
    {0x0314U, 0x00000001U},
};
const unsigned pearl_audio_afe_sequence_count =
    sizeof(pearl_audio_afe_sequence) / sizeof(pearl_audio_afe_sequence[0]);

const struct pearl_audio_reg pearl_audio_tfa9873_sequence[] = {
    {0x02U, 0x0628U}, /* AUDFS = 48 kHz */
    {0x04U, 0x0241U}, {0x05U, 0x1000U}, {0x08U, 0x0002U},
    {0x61U, 0x0183U}, {0x63U, 0x005aU}, {0x6fU, 0x0083U},
    {0x70U, 0xa3fbU}, {0x73U, 0x0187U}, {0x83U, 0x009aU},
    {0x85U, 0x0380U}, {0xd5U, 0x004dU},
    /* TDM/I2S input: two 32-bit slots, 64 BCK per frame, 16-bit sample */
    {0x20U, 0x2883U}, {0x21U, 0xc1f0U}, {0x22U, 0x047cU}, {0x23U, 0x000bU},
};
const unsigned pearl_audio_tfa9873_sequence_count =
    sizeof(pearl_audio_tfa9873_sequence) /
    sizeof(pearl_audio_tfa9873_sequence[0]);

static int tfa_get(const struct pearl_audio_io *io, unsigned address,
                   unsigned reg, lk_u32 *value)
{
    unsigned char r = (unsigned char)reg, v[2];
    if (io->transfer(io->context, address, &r, 1, v, 2))
        return -1;
    *value = ((lk_u32)v[0] << 8) | v[1];
    return 0;
}

static int tfa_put(const struct pearl_audio_io *io, unsigned address,
                   unsigned reg, lk_u32 value,
                   struct pearl_audio_tfa_state *s)
{
    unsigned char b[3];
    b[0] = (unsigned char)reg;
    b[1] = (unsigned char)(value >> 8);
    b[2] = (unsigned char)value;
    if (io->transfer(io->context, address, b, 3, 0, 0))
        return -1;
    s->writes++;
    return 0;
}

int pearl_audio_tfa_status(const struct pearl_audio_io *io, unsigned address,
                           struct pearl_audio_tfa_state *s)
{
    if (!io || !io->transfer || !s)
        return -1;
    if (tfa_get(io, address, PEARL_AUDIO_TFA_ID_REG, &s->id) ||
        tfa_get(io, address, PEARL_AUDIO_TFA_SYS0, &s->sys0) ||
        tfa_get(io, address, PEARL_AUDIO_TFA_SYS1, &s->sys1) ||
        tfa_get(io, address, PEARL_AUDIO_TFA_GAIN, &s->gain) ||
        tfa_get(io, address, PEARL_AUDIO_TFA_FLAGS0, &s->flags0) ||
        tfa_get(io, address, PEARL_AUDIO_TFA_FLAGS1, &s->flags1))
        return -1;
    return 0;
}

static int tfa_fail(struct pearl_audio_tfa_state *s, int step)
{
    s->error = step;
    return -1;
}

int pearl_audio_tfa_init(const struct pearl_audio_io *io, unsigned address,
                         struct pearl_audio_tfa_state *s)
{
    lk_u32 v = 0;
    unsigned i;
    if (!s)
        return -1;
    s->id = s->sys0 = s->sys1 = s->gain = s->flags0 = s->flags1 = 0;
    s->writes = 0;
    s->error = 0;
    if (!io || !io->transfer ||
        (address != PEARL_AUDIO_TFA_LEFT && address != PEARL_AUDIO_TFA_RIGHT))
        return tfa_fail(s, -1);
    if (tfa_get(io, address, PEARL_AUDIO_TFA_ID_REG, &s->id))
        return tfa_fail(s, -2);
    if ((s->id & 0xffU) != PEARL_AUDIO_TFA9873_REV)
        return tfa_fail(s, -3);
    /* key2 unlock of the hidden registers, as the vendor driver does */
    if (tfa_put(io, address, 0x0fU, 0x5a6bU, s) ||
        tfa_get(io, address, 0xfbU, &v) ||
        tfa_put(io, address, 0xa0U, (v ^ 0x005aU) & 0xffffU, s) ||
        tfa_put(io, address, 0xa1U, 0x005aU, s) ||
        tfa_put(io, address, 0x0fU, 0x0000U, s))
        return tfa_fail(s, -4);
    for (i = 0; i < pearl_audio_tfa9873_sequence_count; i++)
        if (tfa_put(io, address, pearl_audio_tfa9873_sequence[i].offset,
                    pearl_audio_tfa9873_sequence[i].value, s))
            return tfa_fail(s, -10 - (int)i);
    /* Left takes TDM slot 0, Right slot 1 (Android's 2-slot layout). */
    if (tfa_put(io, address, 0x26U,
                address == PEARL_AUDIO_TFA_LEFT ? 0x0010U : 0x1001U, s) ||
        tfa_put(io, address, 0x27U,
                address == PEARL_AUDIO_TFA_LEFT ? 0x0001U : 0x0000U, s))
        return tfa_fail(s, -5);
    /* MANSCONF: the hardware manager runs the power-up sequence. */
    if (tfa_get(io, address, PEARL_AUDIO_TFA_SYS1, &v) ||
        tfa_put(io, address, PEARL_AUDIO_TFA_SYS1, v | (1U << 2), s))
        return tfa_fail(s, -6);
    /* Leave power-down: PWDN=0, AMPE=1, DCA=1. */
    if (tfa_get(io, address, PEARL_AUDIO_TFA_SYS0, &v) ||
        tfa_put(io, address, PEARL_AUDIO_TFA_SYS0,
                (v & ~1U) | (1U << 3) | (1U << 4), s))
        return tfa_fail(s, -7);
    if (pearl_audio_tfa_status(io, address, s))
        return tfa_fail(s, -8);
    return 0;
}

int pearl_audio_afe_setup(const struct pearl_audio_io *io)
{
    unsigned i;
    if (!io || !io->afe_write32)
        return -1;
    for (i = 0; i < pearl_audio_afe_sequence_count; i++)
        if (io->afe_write32(io->context,
                            PEARL_AUDIO_AFE_BASE +
                                pearl_audio_afe_sequence[i].offset,
                            pearl_audio_afe_sequence[i].value))
            return -2 - (int)i;
    return 0;
}

/* sin(i * pi / 128) for i = 0..64 in Q15. */
static const short sine_quarter[65] = {
    0, 804, 1608, 2410, 3212, 4011, 4808, 5602,
    6393, 7179, 7962, 8739, 9512, 10278, 11039, 11793,
    12539, 13279, 14010, 14732, 15446, 16151, 16846, 17530,
    18204, 18868, 19519, 20159, 20787, 21403, 22005, 22594,
    23170, 23731, 24279, 24811, 25329, 25832, 26319, 26790,
    27245, 27683, 28105, 28510, 28898, 29268, 29621, 29956,
    30273, 30571, 30852, 31113, 31356, 31580, 31785, 31971,
    32137, 32285, 32412, 32521, 32609, 32678, 32728, 32757,
    32767,
};

static int sine_q15(lk_u32 phase)
{
    unsigned index = phase >> 24, at = index & 63U;
    switch (index >> 6) {
    case 0: return sine_quarter[at];
    case 1: return sine_quarter[64U - at];
    case 2: return -sine_quarter[at];
    default: return -sine_quarter[64U - at];
    }
}

void pearl_audio_loop_clear(volatile lk_u32 *slots, unsigned frames)
{
    unsigned i;
    if (!slots)
        return;
    for (i = 0; i < frames * 2U; i++)
        slots[i] = 0;
}

void pearl_audio_tone_fill(volatile lk_u32 *slots, unsigned frames,
                           unsigned cycles, unsigned amplitude, unsigned mask)
{
    unsigned i;
    if (!slots || !frames)
        return;
    if (amplitude > 32767U)
        amplitude = 32767U;
    for (i = 0; i < frames; i++) {
        lk_u32 phase =
            (lk_u32)((((unsigned long long)i * cycles) << 32) / frames);
        int sample = sine_q15(phase) * (int)amplitude / 32767;
        lk_u32 word = (lk_u32)(unsigned short)(short)sample << 16;
        slots[2U * i] = (mask & 1U) ? word : 0;
        slots[2U * i + 1U] = (mask & 2U) ? word : 0;
    }
}

unsigned pearl_audio_loop_put(volatile lk_u32 *slots, unsigned frames,
                              unsigned *index, const short *pcm,
                              unsigned count)
{
    unsigned i, at;
    if (!slots || !frames || !index || !pcm)
        return 0;
    at = *index % frames;
    for (i = 0; i < count; i++) {
        slots[2U * at] = (lk_u32)(unsigned short)pcm[2U * i] << 16;
        slots[2U * at + 1U] = (lk_u32)(unsigned short)pcm[2U * i + 1U] << 16;
        at = at + 1U == frames ? 0 : at + 1U;
    }
    *index = at;
    return count;
}

unsigned pearl_audio_pace(unsigned long long queued, unsigned frames,
                          unsigned long long played, unsigned *late)
{
    unsigned long long ahead;
    if (late)
        *late = queued <= played;
    if (queued <= played)
        return 0;
    ahead = queued + frames - played;
    if (ahead <= PEARL_AUDIO_PACE_HIGH)
        return 0;
    return (unsigned)(((ahead - PEARL_AUDIO_PACE_HIGH) * 1000000ULL +
                       PEARL_AUDIO_RATE - 1U) /
                      PEARL_AUDIO_RATE);
}
