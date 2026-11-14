/* SPDX-License-Identifier: MIT */
/* Host model for the Pearl speaker stage: two TFA9873 register files behind
 * a fake I2C6 bus, an AFE write recorder and the DL1 loop helpers. */
#include <lk/pearl_audio_probe.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, \
                    #cond);                                                  \
            exit(1);                                                         \
        }                                                                    \
    } while (0)

struct tfa_model {
    unsigned short regs[2][256];
    unsigned transfers, fail_at, bad_shape;
    unsigned writes;
    unsigned char write_addr[256], write_reg[256];
    unsigned short write_value[256];
};

static int tfa_index(unsigned address)
{
    return address == 0x34U ? 0 : address == 0x35U ? 1 : -1;
}

static int model_transfer(void *context, unsigned address,
                          const unsigned char *tx, unsigned nt,
                          unsigned char *rx, unsigned nr)
{
    struct tfa_model *m = context;
    int which = tfa_index(address);
    m->transfers++;
    if (m->fail_at && m->transfers == m->fail_at)
        return -1;
    if (which < 0)
        return -1; /* no ACK */
    if (nt == 1 && nr == 2 && rx) {
        unsigned short v = m->regs[which][tx[0]];
        rx[0] = (unsigned char)(v >> 8);
        rx[1] = (unsigned char)v;
        return 0;
    }
    if (nt == 3 && nr == 0 && !rx) {
        unsigned short v = (unsigned short)((tx[1] << 8) | tx[2]);
        m->regs[which][tx[0]] = v;
        if (m->writes < 256) {
            m->write_addr[m->writes] = (unsigned char)address;
            m->write_reg[m->writes] = tx[0];
            m->write_value[m->writes] = v;
        }
        m->writes++;
        return 0;
    }
    m->bad_shape++;
    return -1;
}

static void model_reset(struct tfa_model *m)
{
    memset(m, 0, sizeof(*m));
    for (int i = 0; i < 2; i++) {
        m->regs[i][0x03] = 0x0b73;  /* TFA9873 as logged on the phone */
        m->regs[i][0x00] = 0x0001;  /* PWDN after reset */
        m->regs[i][0x01] = 0x8100;  /* unrelated SYS1 bits must survive */
        m->regs[i][0xfb] = 0x1234;  /* key2 seed */
        m->regs[i][0x52] = 0x0300;
        m->regs[i][0x10] = 0x0042;
        m->regs[i][0x11] = 0x0007;
    }
}

struct afe_model {
    unsigned count, fail_at;
    lk_u32 address[64], value[64];
};

static int model_afe_write(void *context, lk_u32 address, lk_u32 value)
{
    struct afe_model *a = context;
    if (a->fail_at && a->count + 1U == a->fail_at)
        return -1;
    if (a->count < 64) {
        a->address[a->count] = address;
        a->value[a->count] = value;
    }
    a->count++;
    return 0;
}

static void check_tfa(unsigned address)
{
    struct tfa_model m;
    struct pearl_audio_io io = {&m, 0, 0, model_transfer, 0, 0};
    struct pearl_audio_tfa_state s;
    int which = tfa_index(address);
    model_reset(&m);
    CHECK(pearl_audio_tfa_init(&io, address, &s) == 0);
    CHECK(s.error == 0);
    CHECK(m.bad_shape == 0);
    /* 4 unlock + 16 vendor/TDM + 2 slot + SYS1 + SYS0 */
    CHECK(s.writes == 24 && m.writes == 24);
    CHECK(pearl_audio_tfa9873_sequence_count == 16);
    /* key2 unlock order: 0x0f=0x5a6b, 0xa0=0xfb^0x5a, 0xa1=0x5a, 0x0f=0 */
    CHECK(m.write_reg[0] == 0x0f && m.write_value[0] == 0x5a6b);
    CHECK(m.write_reg[1] == 0xa0 && m.write_value[1] == (0x1234 ^ 0x005a));
    CHECK(m.write_reg[2] == 0xa1 && m.write_value[2] == 0x005a);
    CHECK(m.write_reg[3] == 0x0f && m.write_value[3] == 0x0000);
    for (unsigned i = 0; i < 16; i++) {
        CHECK(m.write_reg[4 + i] == pearl_audio_tfa9873_sequence[i].offset);
        CHECK(m.write_value[4 + i] == pearl_audio_tfa9873_sequence[i].value);
    }
    CHECK(m.regs[which][0x02] == 0x0628); /* AUDFS 48 kHz */
    CHECK(m.regs[which][0x20] == 0x2883 && m.regs[which][0x23] == 0x000b);
    CHECK(m.regs[which][0x26] == (address == 0x34 ? 0x0010 : 0x1001));
    CHECK(m.regs[which][0x27] == (address == 0x34 ? 0x0001 : 0x0000));
    CHECK(m.regs[which][0x01] == (0x8100 | 0x0004)); /* MANSCONF only */
    CHECK(m.regs[which][0x00] == 0x0018); /* PWDN=0, AMPE=1, DCA=1 */
    /* the last two writes are SYS1 then SYS0 */
    CHECK(m.write_reg[22] == 0x01 && m.write_reg[23] == 0x00);
    /* the other amplifier was never addressed by a write */
    for (unsigned i = 0; i < m.writes; i++)
        CHECK(m.write_addr[i] == address);
    CHECK(s.id == 0x0b73 && s.sys0 == 0x0018 && s.sys1 == 0x8104);
    CHECK(s.gain == 0x0300 && s.flags0 == 0x0042 && s.flags1 == 0x0007);
}

static void check_tfa_refusals(void)
{
    struct tfa_model m;
    struct pearl_audio_io io = {&m, 0, 0, model_transfer, 0, 0};
    struct pearl_audio_tfa_state s;

    model_reset(&m);
    m.regs[0][0x03] = 0x0b74; /* a TFA9874 needs a different sequence */
    CHECK(pearl_audio_tfa_init(&io, 0x34, &s) == -1 && s.error == -3);
    CHECK(m.writes == 0);

    model_reset(&m);
    CHECK(pearl_audio_tfa_init(&io, 0x36, &s) == -1 && s.error == -1);
    CHECK(m.transfers == 0);

    CHECK(pearl_audio_tfa_init(0, 0x34, &s) == -1 && s.error == -1);
    CHECK(pearl_audio_tfa_init(&io, 0x34, 0) == -1);
    CHECK(pearl_audio_tfa_status(&io, 0x34, 0) == -1);
}

/* Fail every transfer position in turn: init must stop at the failure,
 * report a negative step and never write afterwards. */
static void check_tfa_faults(void)
{
    struct tfa_model clean;
    struct pearl_audio_io io = {&clean, 0, 0, model_transfer, 0, 0};
    struct pearl_audio_tfa_state s;
    model_reset(&clean);
    CHECK(pearl_audio_tfa_init(&io, 0x35, &s) == 0);
    unsigned total = clean.transfers;
    CHECK(total > 24);
    for (unsigned k = 1; k <= total; k++) {
        struct tfa_model m;
        model_reset(&m);
        m.fail_at = k;
        io.context = &m;
        CHECK(pearl_audio_tfa_init(&io, 0x35, &s) == -1);
        CHECK(s.error < 0);
        CHECK(m.transfers == k);
        CHECK(m.bad_shape == 0);
        CHECK(s.writes == m.writes);
    }
}

static void check_afe(void)
{
    struct afe_model a;
    struct pearl_audio_io io = {&a, 0, 0, 0, 0, model_afe_write};
    memset(&a, 0, sizeof(a));
    CHECK(pearl_audio_afe_setup(&io) == 0);
    CHECK(a.count == pearl_audio_afe_sequence_count);
    CHECK(a.count == 16);
    for (unsigned i = 0; i < a.count; i++) {
        CHECK(a.address[i] ==
              PEARL_AUDIO_AFE_BASE + pearl_audio_afe_sequence[i].offset);
        CHECK(a.value[i] == pearl_audio_afe_sequence[i].value);
        /* stays inside the register window and never starts the memif */
        CHECK(pearl_audio_afe_sequence[i].offset < PEARL_AUDIO_AFE_WINDOW);
        CHECK(pearl_audio_afe_sequence[i].offset != PEARL_AUDIO_AFE_AGENT_ON);
    }
    /* the DL1 loop is exactly the 16 KiB of AFE SRAM */
    int base = -1, end = -1, i2s3 = -1, dac = -1;
    for (unsigned i = 0; i < a.count; i++) {
        if (a.address[i] == PEARL_AUDIO_AFE_BASE + PEARL_AUDIO_AFE_DL1_BASE)
            base = (int)i;
        if (a.address[i] == PEARL_AUDIO_AFE_BASE + PEARL_AUDIO_AFE_DL1_END)
            end = (int)i;
        if (a.address[i] == PEARL_AUDIO_AFE_BASE + PEARL_AUDIO_AFE_I2S3_CON)
            i2s3 = (int)i;
        if (a.address[i] == PEARL_AUDIO_AFE_BASE + PEARL_AUDIO_AFE_DAC_CON0)
            dac = (int)i;
    }
    CHECK(base >= 0 && a.value[base] == 0x1e102000U);
    CHECK(end >= 0 && a.value[end] == 0x1e105fffU);
    CHECK(i2s3 >= 0 && a.value[i2s3] == 0x00000a0bU);
    CHECK(dac >= 0 && a.value[dac] == 0x00000001U);
    CHECK(PEARL_AUDIO_DL1_FRAMES == 2048U);
    CHECK(PEARL_AUDIO_AFE_SRAM == PEARL_AUDIO_AFE_BASE + PEARL_AUDIO_AFE_WINDOW);

    struct pearl_audio_io none = {&a, 0, 0, 0, 0, 0};
    CHECK(pearl_audio_afe_setup(&none) == -1);
    CHECK(pearl_audio_afe_setup(0) == -1);
    for (unsigned k = 1; k <= 16; k++) {
        memset(&a, 0, sizeof(a));
        a.fail_at = k;
        CHECK(pearl_audio_afe_setup(&io) < 0);
        CHECK(a.count == k - 1U);
    }
}

static int sample_of(lk_u32 word)
{
    CHECK((word & 0xffffU) == 0); /* 16-bit sample in bits 31:16 */
    return (short)(word >> 16);
}

static void check_tone(void)
{
    enum { FRAMES = PEARL_AUDIO_DL1_FRAMES };
    static lk_u32 loop[FRAMES * 2 + 2];
    for (unsigned mask = 1; mask <= 3; mask++) {
        for (unsigned i = 0; i < FRAMES * 2 + 2; i++)
            loop[i] = 0xdeadbeefU;
        pearl_audio_tone_fill(loop, FRAMES, 32, PEARL_AUDIO_BEEP_AMPLITUDE,
                              mask);
        CHECK(loop[FRAMES * 2] == 0xdeadbeefU); /* no overrun */
        CHECK(loop[FRAMES * 2 + 1] == 0xdeadbeefU);
        int peak = 0, crossings = 0, prev = 0;
        for (unsigned i = 0; i < FRAMES; i++) {
            int l = sample_of(loop[2 * i]), r = sample_of(loop[2 * i + 1]);
            int s = (mask & 1) ? l : r;
            CHECK((mask & 1) || l == 0);
            CHECK((mask & 2) || r == 0);
            if (mask == 3)
                CHECK(l == r);
            if (abs(s) > peak)
                peak = abs(s);
            /* 64 frames per period: the loop repeats seamlessly */
            int next = (mask & 1) ? sample_of(loop[2 * ((i + 64) % FRAMES)])
                                  : sample_of(loop[2 * ((i + 64) % FRAMES) + 1]);
            CHECK(next == s);
            if (i && ((prev < 0 && s >= 0) || (prev >= 0 && s < 0)))
                crossings++;
            prev = s;
        }
        CHECK(peak <= (int)PEARL_AUDIO_BEEP_AMPLITUDE);
        CHECK(peak >= (int)PEARL_AUDIO_BEEP_AMPLITUDE - 2);
        CHECK(crossings >= 62 && crossings <= 64); /* 32 cycles */
    }
    /* amplitude is clamped to full scale, zero amplitude is silence */
    pearl_audio_tone_fill(loop, FRAMES, 16, 70000, 3);
    for (unsigned i = 0; i < FRAMES * 2; i++)
        CHECK(abs(sample_of(loop[i])) <= 32767);
    pearl_audio_tone_fill(loop, FRAMES, 32, 0, 3);
    for (unsigned i = 0; i < FRAMES * 2; i++)
        CHECK(loop[i] == 0);
    pearl_audio_tone_fill(0, FRAMES, 32, 100, 3);
    pearl_audio_loop_clear(loop, 4);
    for (unsigned i = 0; i < 8; i++)
        CHECK(loop[i] == 0);
}

static void check_put(void)
{
    static lk_u32 loop[2 * 8 + 2];
    short pcm[2 * 6] = {1, -1, 32767, -32768, 2, 3, 4, 5, 6, 7, 8, 9};
    unsigned index = 5;
    for (unsigned i = 0; i < 18; i++)
        loop[i] = 0xdeadbeefU;
    CHECK(pearl_audio_loop_put(loop, 8, &index, pcm, 6) == 6);
    CHECK(index == 3); /* 5 + 6 wraps at 8 */
    CHECK(loop[2 * 5] == 0x00010000U && loop[2 * 5 + 1] == 0xffff0000U);
    CHECK(loop[2 * 6] == 0x7fff0000U && loop[2 * 6 + 1] == 0x80000000U);
    CHECK(loop[2 * 0] == 0x00040000U && loop[2 * 0 + 1] == 0x00050000U);
    CHECK(loop[2 * 2] == 0x00080000U && loop[2 * 2 + 1] == 0x00090000U);
    CHECK(loop[2 * 3] == 0xdeadbeefU && loop[2 * 4] == 0xdeadbeefU);
    CHECK(loop[16] == 0xdeadbeefU && loop[17] == 0xdeadbeefU);
    /* an out-of-range index is reduced into the loop first */
    index = 8 * 3 + 1;
    CHECK(pearl_audio_loop_put(loop, 8, &index, pcm, 1) == 1);
    CHECK(index == 2 && loop[2] == 0x00010000U);
    CHECK(pearl_audio_loop_put(loop, 0, &index, pcm, 1) == 0);
    CHECK(pearl_audio_loop_put(0, 8, &index, pcm, 1) == 0);
    CHECK(pearl_audio_loop_put(loop, 8, 0, pcm, 1) == 0);
    CHECK(pearl_audio_loop_put(loop, 8, &index, 0, 1) == 0);
}

static void check_pace(void)
{
    unsigned late = 9;
    CHECK(PEARL_AUDIO_PACE_HIGH == 1536U);
    CHECK(pearl_audio_pace(1000, 512, 0, &late) == 0 && late == 0);
    CHECK(pearl_audio_pace(1024, 512, 0, &late) == 0 && late == 0);
    CHECK(pearl_audio_pace(1025, 512, 0, &late) == 21 && late == 0);
    CHECK(pearl_audio_pace(2048, 512, 1000, &late) == 500 && late == 0);
    CHECK(pearl_audio_pace(500, 512, 500, &late) == 0 && late == 1);
    CHECK(pearl_audio_pace(400, 512, 500, &late) == 0 && late == 1);
    CHECK(pearl_audio_pace(1000000000000ULL, 512, 1000000000000ULL - 100,
                           &late) == 0 && late == 0);
    CHECK(pearl_audio_pace(1025, 512, 0, 0) == 21);
    /* the writer never gets a whole loop ahead: after waiting the returned
     * time, the same chunk fits under the high mark */
    for (unsigned long long q = 1; q < 6000; q += 37) {
        for (unsigned f = 1; f <= 512; f += 73) {
            unsigned long long played = q > 1500 ? q - 1500 : 0;
            unsigned w = pearl_audio_pace(q, f, played, &late);
            unsigned long long caught = played + (unsigned long long)w *
                PEARL_AUDIO_RATE / 1000000ULL;
            if (!late)
                CHECK(q + f - caught <= PEARL_AUDIO_PACE_HIGH + 1U);
            CHECK(q + f - played < PEARL_AUDIO_DL1_FRAMES + 512U);
        }
    }
}

int main(void)
{
    check_pace();
    check_tfa(0x34);
    check_tfa(0x35);
    check_tfa_refusals();
    check_tfa_faults();
    check_afe();
    check_tone();
    check_put();
    puts("pearl_audio_speaker_test: ok");
    return 0;
}
