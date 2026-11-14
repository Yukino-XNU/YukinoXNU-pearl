/* SPDX-License-Identifier: MIT */
/* Host model of the TFA9874 reset/revision probe: MTK GPIO set/clear aliases,
 * IMP_IIC_WRAP_C gate semantics and the 8-bit-register/16-bit-value I2C
 * transfer shape. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <lk/pearl_audio_probe.h>

#define PIN 213U
#define GROUP (PIN / 32U * 16U)
#define BIT (1U << (PIN % 32U))
#define PIN_MODE_REG (0x300U + PIN / 8U * 16U)
#define PIN_MODE_SHIFT ((PIN % 8U) * 4U)

static uint32_t clock_regs[0x1000 / 4], gpio_regs[0x1000 / 4];
static uint32_t spm_regs[0x1000 / 4], afe_regs[0x2000 / 4];
static int left_rev, right_rev;
static unsigned appear_after_pairs, transfers;
static unsigned clock_clear_writes, clock_set_writes;
static int clock_bad, spm_bad, afe_bad;

static int clock_read(void *context, uint32_t address, uint32_t *value)
{
    (void)context;
    uint32_t page = address & ~0xfffU;
    if (!value)
        return -1;
    if (clock_bad) {
        *value = 0xffffffffU;
        return 0;
    }
    if (page == PEARL_AUDIO_CLOCK_BASE) {
        *value = clock_regs[(address & 0xfffU) / 4];
        return 0;
    }
    if (page == PEARL_AUDIO_SPM_BASE) {
        if (spm_bad) {
            *value = 0xffffffffU;
            return 0;
        }
        *value = spm_regs[(address & 0xfffU) / 4];
        return 0;
    }
    if (page >= PEARL_AUDIO_AFE_BASE &&
        page < PEARL_AUDIO_AFE_BASE + 0x2000U) {
        if (afe_bad) {
            *value = 0xffffffffU;
            return 0;
        }
        unsigned at = (page - PEARL_AUDIO_AFE_BASE) + (address & 0xfffU);
        *value = afe_regs[at / 4];
        return 0;
    }
    return -1;
}

static int clock_write(void *context, uint32_t address, uint32_t value)
{
    (void)context;
    if ((address & ~0xfffU) != PEARL_AUDIO_CLOCK_BASE)
        return -1;
    unsigned offset = address & 0xfffU;
    if (offset == 0xe04U) {
        ++clock_clear_writes;
        clock_regs[0xe00 / 4] &= ~value;
    } else if (offset == 0xe08U) {
        ++clock_set_writes;
        clock_regs[0xe00 / 4] |= value;
    } else {
        clock_regs[offset / 4] = value;
    }
    return 0;
}

/* MTK GPIO banks expose OUT/DIR as a latch plus SET (+4) and CLR (+8)
 * aliases. lk_mtk_gpio_output() relies on them, so the model implements the
 * same read-back for both the low bank (0x00) and the DOUT bank (0x100). */
static uint32_t gpio_read(void *context, unsigned offset)
{
    (void)context;
    if (offset > 0xffcU || (offset & 3))
        return ~0U;
    if ((offset >= 4 && offset < 0xa0) || (offset >= 0x104 && offset < 0x1a0)) {
        unsigned base = offset & ~0xcU;
        if (offset == base + 4 || offset == base + 8)
            return gpio_regs[base / 4];
    }
    return gpio_regs[offset / 4];
}

static void gpio_write(void *context, unsigned offset, uint32_t value)
{
    (void)context;
    if (offset > 0xffcU || (offset & 3))
        return;
    if ((offset >= 4 && offset < 0xa0) || (offset >= 0x104 && offset < 0x1a0)) {
        unsigned base = offset & ~0xcU;
        if (offset == base + 4) {
            gpio_regs[base / 4] |= value;
            return;
        }
        if (offset == base + 8) {
            gpio_regs[base / 4] &= ~value;
            return;
        }
    }
    gpio_regs[offset / 4] = value;
}

static unsigned reset_level(void)
{
    return (gpio_regs[(0x100 + GROUP) / 4] >> (PIN % 32U)) & 1U;
}

static int transfer(void *context, unsigned address,
                    const unsigned char *tx, unsigned nt,
                    unsigned char *rx, unsigned nr)
{
    (void)context;
    assert(nt == 1 && nr == 2 && tx && rx);
    assert(tx[0] == PEARL_AUDIO_TFA_ID_REG);
    unsigned pair = transfers / 2;
    ++transfers;
    if (pair < appear_after_pairs)
        return -1;
    if (address == PEARL_AUDIO_TFA_LEFT && left_rev >= 0) {
        rx[0] = 0;
        rx[1] = (unsigned char)left_rev;
        return 0;
    }
    if (address == PEARL_AUDIO_TFA_RIGHT && right_rev >= 0) {
        rx[0] = 0;
        rx[1] = (unsigned char)right_rev;
        return 0;
    }
    return -1;
}

static void delay_us(void *context, unsigned microseconds)
{
    (void)context;
    assert(microseconds == 1000 || microseconds == PEARL_AUDIO_RESET_DELAY_US);
}

static void reset_model(void)
{
    memset(clock_regs, 0, sizeof(clock_regs));
    memset(gpio_regs, 0, sizeof(gpio_regs));
    memset(spm_regs, 0, sizeof(spm_regs));
    memset(afe_regs, 0, sizeof(afe_regs));
    clock_regs[0xe00 / 4] = PEARL_AUDIO_CLOCK_GATE;
    /* Inherited pin state: alternate function 3, input, output latch low. */
    gpio_regs[PIN_MODE_REG / 4] = 3U << PIN_MODE_SHIFT;
    /* PD_AUDIO on, AFE gates running, I2S3 on function 1. */
    spm_regs[0xe14 / 4] = 0xc000000fU;
    afe_regs[0x0 / 4] = 1U << 2;
    afe_regs[0x8 / 4] = 1U << PEARL_AUDIO_I2S3_BCLK_SHIFT;
    afe_regs[PEARL_AUDIO_AFE_I2S3_CON / 4] = 1U;
    gpio_regs[0x320 / 4] = (1U << 20) | (1U << 24);
    gpio_regs[0x330 / 4] = 1U;
    left_rev = right_rev = PEARL_AUDIO_TFA9874_REV;
    appear_after_pairs = transfers = 0;
    clock_clear_writes = clock_set_writes = 0;
    clock_bad = spm_bad = afe_bad = 0;
}

static int run(struct pearl_audio_report *report)
{
    struct lk_gpio_io gpio = {gpio_regs, gpio_read, gpio_write, NULL};
    struct pearl_audio_io io = {NULL, clock_read, clock_write, transfer,
        delay_us, 0};
    return pearl_audio_probe(&gpio, &io, report);
}

static int prereq(struct pearl_audio_report *report)
{
    struct lk_gpio_io gpio = {gpio_regs, gpio_read, gpio_write, NULL};
    struct pearl_audio_io io = {NULL, clock_read, clock_write, transfer,
        delay_us, 0};
    return pearl_audio_prereq(&gpio, &io, report);
}

int main(void)
{
    struct pearl_audio_report report;

    /* Inherited I2C6 gate is enabled only when gated; default polarity is
     * HIGH for 10 ms then LOW, and both amplifiers answer on the first try. */
    reset_model();
    assert(run(&report) == 0);
    assert(report.clock_snapshot_valid && report.clock_enabled);
    assert(report.clock_before == PEARL_AUDIO_CLOCK_GATE);
    assert(report.clock_after == 0 && clock_clear_writes == 1 &&
        clock_set_writes == 0);
    assert(report.attempts == 1 && transfers == 2);
    assert(report.left_valid && report.right_valid);
    assert((report.left_id & 0xffU) == PEARL_AUDIO_TFA9874_REV);
    assert((report.right_id & 0xffU) == PEARL_AUDIO_TFA9874_REV);
    assert(reset_level() == 0); /* deasserted after the vendor order */
    assert(((gpio_regs[PIN_MODE_REG / 4] >> PIN_MODE_SHIFT) & 7U) == 0 &&
        ((gpio_regs[GROUP / 4] >> (PIN % 32U)) & 1U) == 1);

    /* The live board reports TFA9873 (0x73), not the DT's 0x74. */
    reset_model();
    left_rev = right_rev = PEARL_AUDIO_TFA9873_REV;
    assert(run(&report) == 0);
    assert(report.left_valid && report.right_valid);
    assert((report.left_id & 0xffU) == PEARL_AUDIO_TFA9873_REV &&
        (report.right_id & 0xffU) == PEARL_AUDIO_TFA9873_REV);

    /* An already-running gate must not be written at all. */
    reset_model();
    clock_regs[0xe00 / 4] = 0xb0U;
    assert(run(&report) == 0);
    assert(!report.clock_enabled && clock_clear_writes == 0 &&
        clock_set_writes == 0);

    /* Wrong board polarity: the second order brings the pair up. */
    reset_model();
    appear_after_pairs = 1;
    assert(run(&report) == 0);
    assert(report.attempts == 2 && transfers == 4);
    assert(report.left_valid && report.right_valid);
    assert(reset_level() == 1);

    /* Right amplifier absent but the left one answered: keep the shared
     * reset line deasserted so the identified amplifier stays out of reset. */
    reset_model();
    right_rev = -1;
    assert(run(&report) == 1);
    assert(report.attempts == 2 && report.left_valid && !report.right_valid);
    assert(report.right_error < 0 && report.left_error == 0);
    assert(((gpio_regs[PIN_MODE_REG / 4] >> PIN_MODE_SHIFT) & 7U) == 0);
    assert(((gpio_regs[GROUP / 4] >> (PIN % 32U)) & 1U) == 1);
    assert(reset_level() == 0 && report.reset_before.mode == 3 &&
        report.reset_after.mode == 0);

    /* Neither amplifier responds: restore the inherited GPIO state. */
    reset_model();
    left_rev = right_rev = -1;
    assert(run(&report) == 1);
    assert(report.attempts == 2 && !report.left_valid && !report.right_valid);
    assert(((gpio_regs[PIN_MODE_REG / 4] >> PIN_MODE_SHIFT) & 7U) == 3);
    assert(((gpio_regs[GROUP / 4] >> (PIN % 32U)) & 1U) == 0);
    assert(reset_level() == 0 && report.reset_before.mode == 3 &&
        report.reset_after.mode == 3);

    /* Unexpected revision is not a TFA9874. */
    reset_model();
    left_rev = 0x72;
    assert(run(&report) == 1);
    assert(!report.left_valid && report.right_valid);
    assert((report.left_id & 0xffU) == 0x72);

    /* An unreadable gate stops before any reset or transfer. */
    reset_model();
    clock_bad = 1;
    assert(run(&report) == -1);
    assert(report.clock_error < 0 && transfers == 0 &&
        clock_clear_writes == 0);
    assert(((gpio_regs[PIN_MODE_REG / 4] >> PIN_MODE_SHIFT) & 7U) == 3 &&
        reset_level() == 0);

    /* Stage 2 prerequisites: PD_AUDIO, AFE gates and I2S3 pinmux. */
    reset_model();
    assert(prereq(&report) == 0);
    assert(report.pd_ack == 3 && report.pd_power_bits == 0x0f);
    assert(report.afe_valid && (report.afe_gate0 & (1U << 2)));
    assert(report.afe_gate2 & (1U << PEARL_AUDIO_I2S3_BCLK_SHIFT));
    assert(report.afe_i2s3 & 1U);
    assert(report.i2s3_pins_on && report.i2s3_mode[0] == 1 &&
        report.i2s3_mode[1] == 1 && report.i2s3_mode[2] == 1);

    /* A powered-off domain must not cause AFE reads. */
    reset_model();
    spm_regs[0xe14 / 4] = 0;
    assert(prereq(&report) == 0);
    assert(report.pd_ack == 0 && !report.afe_valid);

    /* I2S3 pins still in their off/input function. */
    reset_model();
    gpio_regs[0x320 / 4] = 0;
    gpio_regs[0x330 / 4] = 0;
    assert(prereq(&report) == 0 && !report.i2s3_pins_on &&
        report.afe_valid);

    reset_model();
    spm_bad = 1;
    assert(prereq(&report) == -1 && report.prereq_error < 0);

    reset_model();
    afe_bad = 1;
    assert(prereq(&report) == -1 && report.prereq_error < 0);

    puts("PASS: actual TFA98xx reset/revision probe (0x73/0x74), I2C6 gate, both polarities, GPIO restore, and read-only PD_AUDIO/AFE/I2S3 prerequisites");
    return 0;
}
