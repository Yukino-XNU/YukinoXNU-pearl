/* SPDX-License-Identifier: MIT */
/* Pearl speaker: TFA98xx identification probe (audio-probe=1) and speaker
 * stage (audio-probe=2/3). I2C6 is inherited from the boot chain and shared
 * with the LM36273 LCD bias; yukino_i2c_open() returns the same locked bus to
 * every caller. audio-probe=1 touches only IMP_IIC_WRAP_C's I2C6 gate,
 * GPIO213 and revision register 0x03. audio-probe>=2 then programs the AFE
 * DL1 -> I2S3 path, both TFA9873 and GPIO160 exactly like the xaga port, on
 * its own thread, and only when PD_AUDIO, its SRAM, the AFE and the I2S3
 * pinmux were all seen up. PD_AUDIO and the clocks are never switched: like
 * xaga, this relies on the boot chain leaving them on. */
#include <lk/pearl_audio_probe.h>
#include <lk/xnu_console.h>
#include <lk/xnu_pmif.h>
#include <lk/xnu_power.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern void delay(int);

#define AUDIO_I2C6_BASE 0x11281000U
#define AUDIO_I2C6_SCL 31U
#define AUDIO_I2C6_SDA 32U
#define AUDIO_GPIO_BASE 0x10005000U
#define AUDIO_PAGE_BYTES 0x1000U

#define AUDIO_AFE_BYTES 0x2000U

struct audio_hardware {
    vm_offset_t clock;
    vm_offset_t spm;
    vm_offset_t afe;
    vm_offset_t gpio;
    struct lk_power_bus bus;
    unsigned bus_open;
};

static struct audio_hardware hardware;

static int audio_read32(void *context, lk_u32 address, lk_u32 *value)
{
    struct audio_hardware *h = context;
    lk_u32 page = address & ~(AUDIO_PAGE_BYTES - 1U);
    vm_offset_t base;
    if (!value)
        return -1;
    if (page == PEARL_AUDIO_CLOCK_BASE)
        base = h->clock;
    else if (page == PEARL_AUDIO_SPM_BASE)
        base = h->spm;
    else if (page >= PEARL_AUDIO_AFE_BASE &&
             page < PEARL_AUDIO_AFE_BASE + AUDIO_AFE_BYTES)
        base = h->afe + (page - PEARL_AUDIO_AFE_BASE);
    else
        return -1;
    if (!base)
        return -1;
    *value = *(volatile lk_u32 *)(base + (address & (AUDIO_PAGE_BYTES - 1U)));
    return 0;
}

static int clock_write32(void *context, lk_u32 address, lk_u32 value)
{
    struct audio_hardware *h = context;
    if (!h->clock ||
        (address & ~(AUDIO_PAGE_BYTES - 1U)) != PEARL_AUDIO_CLOCK_BASE)
        return -1;
    *(volatile lk_u32 *)(h->clock + (address & (AUDIO_PAGE_BYTES - 1U))) = value;
    return 0;
}

static lk_u32 gpio_read32(void *context, unsigned offset)
{
    if (!context || offset > AUDIO_PAGE_BYTES - 4U || (offset & 3))
        return ~0U;
    return *(volatile lk_u32 *)((vm_offset_t)context + offset);
}

static void gpio_write32(void *context, unsigned offset, lk_u32 value)
{
    if (!context || offset > AUDIO_PAGE_BYTES - 4U || (offset & 3))
        return;
    *(volatile lk_u32 *)((vm_offset_t)context + offset) = value;
}

static void audio_delay_us(void *context, unsigned microseconds)
{
    (void)context;
    delay((int)microseconds);
}

static int audio_transfer(void *context, unsigned address,
                          const unsigned char *tx, unsigned nt,
                          unsigned char *rx, unsigned nr)
{
    struct audio_hardware *h = context;
    if (!h->bus_open || !h->bus.transfer)
        return -1;
    return h->bus.transfer(h->bus.context, address, tx, nt, rx, nr);
}

static const char *tfa_name(lk_u32 id)
{
    switch (id & 0xffU) {
    case PEARL_AUDIO_TFA9873_REV: return "TFA9873";
    case PEARL_AUDIO_TFA9874_REV: return "TFA9874";
    default: return "unknown";
    }
}

/* ---- Speaker stage (audio-probe=2/3) ---------------------------------- */

#define AUDIO_UNDERRUN_NS (300ULL * 1000ULL * 1000ULL)
#define AUDIO_SINK_CHUNK (PEARL_AUDIO_DL1_FRAMES / 4U)

/* AFE register window only (0x1e100000..0x1e101fff, already mapped). */
static int afe_write32(void *context, lk_u32 address, lk_u32 value)
{
    struct audio_hardware *h = context;
    if (!h->afe || address < PEARL_AUDIO_AFE_BASE ||
        address >= PEARL_AUDIO_AFE_BASE + PEARL_AUDIO_AFE_WINDOW ||
        (address & 3U))
        return -1;
    *(volatile lk_u32 *)(h->afe + (address - PEARL_AUDIO_AFE_BASE)) = value;
    return 0;
}

struct audio_speaker {
    struct lk_gpio_io gpio;
    struct pearl_audio_io io;
    volatile lk_u32 *loop; /* the DL1 loop in AFE SRAM (device memory) */
    lck_grp_t *group;
    lck_mtx_t *lock;
    unsigned level, running, write_index;
    uint64_t start, last_write;
    unsigned long long queued, frames_in, starts, stops, lates;
};

static struct audio_speaker speaker;
static unsigned speaker_ready;

struct audio_diag_snapshot {
    unsigned probed;
    int probe_rc, prereq_rc, afe_rc, lrc, rrc;
    struct pearl_audio_report report;
    struct pearl_audio_tfa_state left, right;
};
static struct audio_diag_snapshot g_audio_diag;

static lk_u32 afe_reg(lk_u32 offset)
{
    lk_u32 value = 0xffffffffU;
    (void)audio_read32(&hardware, PEARL_AUDIO_AFE_BASE + offset, &value);
    return value;
}

static void speaker_dl1(unsigned on)
{
    (void)afe_write32(&hardware,
                      PEARL_AUDIO_AFE_BASE + PEARL_AUDIO_AFE_AGENT_ON,
                      on ? PEARL_AUDIO_AFE_DL1_ON : 0);
    speaker.running = on;
}

/* Frames the DMA has played since the stream started (48 kHz clock). */
static unsigned long long speaker_played(uint64_t now)
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(now - speaker.start, &ns);
    return ns * 6ULL / 125000ULL;
}

/* One test beep: a seamless whole-cycle loop, 0.6 s, at -18 dBFS. DL1_CUR is
 * sampled before and twice during it, and both amplifiers' status words are
 * read while it plays, so the log shows whether the DMA moved and whether
 * the TFA9873 saw I2S clocks. */
static void speaker_beep(const char *name, unsigned cycles, unsigned mask)
{
    struct pearl_audio_tfa_state l = {.error = 0}, r = {.error = 0};
    lk_u32 cur0, cur1, cur2;
    int lrc, rrc;

    pearl_audio_tone_fill(speaker.loop, PEARL_AUDIO_DL1_FRAMES, cycles,
                          PEARL_AUDIO_BEEP_AMPLITUDE, mask);
    cur0 = afe_reg(PEARL_AUDIO_AFE_DL1_CUR);
    speaker_dl1(1);
    delay(150000);
    cur1 = afe_reg(PEARL_AUDIO_AFE_DL1_CUR);
    lrc = pearl_audio_tfa_status(&speaker.io, PEARL_AUDIO_TFA_LEFT, &l);
    rrc = pearl_audio_tfa_status(&speaker.io, PEARL_AUDIO_TFA_RIGHT, &r);
    cur2 = afe_reg(PEARL_AUDIO_AFE_DL1_CUR);
    delay(450000);
    speaker_dl1(0);
    pearl_audio_loop_clear(speaker.loop, PEARL_AUDIO_DL1_FRAMES);
    printf("YukinoXNU: AUD SPK beep %s %uHz cur=%08x>%08x>%08x L rc=%d sys=%04x flags=%04x/%04x R rc=%d sys=%04x flags=%04x/%04x\n",
        name, cycles * PEARL_AUDIO_RATE / PEARL_AUDIO_DL1_FRAMES, cur0, cur1,
        cur2, lrc, l.sys0, l.flags0, l.flags1, rrc, r.sys0, r.flags0,
        r.flags1);
    delay(500000);
}

static void speaker_thread(void *parameter, wait_result_t wresult)
{
    struct pearl_audio_tfa_state l = {.error = 0}, r = {.error = 0};
    vm_offset_t sram;
    int afe, lrc = -1, rrc = -1;
    (void)parameter;
    (void)wresult;

    sram = ml_io_map(PEARL_AUDIO_AFE_SRAM, PEARL_AUDIO_AFE_SRAM_BYTES);
    speaker.group = lck_grp_alloc_init("pearl-audio", LCK_GRP_ATTR_NULL);
    speaker.lock = speaker.group
                       ? lck_mtx_alloc_init(speaker.group, LCK_ATTR_NULL)
                       : NULL;
    if (!sram || !speaker.lock) {
        printf("YukinoXNU: AUD SPK setup failed sram=%d lock=%d\n",
            sram != 0, speaker.lock != NULL);
        return;
    }
    speaker.loop = (volatile lk_u32 *)sram;
    /* xaga order: silent loop, AFE/I2S3 clocks running, then the amplifiers
     * (their PLL locks to BCK), then the speaker switch. */
    speaker_dl1(0);
    pearl_audio_loop_clear(speaker.loop, PEARL_AUDIO_DL1_FRAMES);
    (void)lk_mtk_gpio_output(&speaker.gpio, PEARL_AUDIO_SPK_SW_PIN, 0);
    afe = pearl_audio_afe_setup(&speaker.io);
    if (!afe) {
        lrc = pearl_audio_tfa_init(&speaker.io, PEARL_AUDIO_TFA_LEFT, &l);
        rrc = pearl_audio_tfa_init(&speaker.io, PEARL_AUDIO_TFA_RIGHT, &r);
    }
    g_audio_diag.afe_rc = afe;
    g_audio_diag.lrc = lrc;
    g_audio_diag.rrc = rrc;
    g_audio_diag.left = l;
    g_audio_diag.right = r;
    if (!lrc || !rrc)
        (void)lk_mtk_gpio_output(&speaker.gpio, PEARL_AUDIO_SPK_SW_PIN, 1);
    printf("YukinoXNU: AUD SPK afe=%d dac=%08x i2s3=%08x dl1=%08x base=%08x cur=%08x end=%08x\n",
        afe, afe_reg(PEARL_AUDIO_AFE_DAC_CON0),
        afe_reg(PEARL_AUDIO_AFE_I2S3_CON), afe_reg(PEARL_AUDIO_AFE_DL1_CON0),
        afe_reg(PEARL_AUDIO_AFE_DL1_BASE), afe_reg(PEARL_AUDIO_AFE_DL1_CUR),
        afe_reg(PEARL_AUDIO_AFE_DL1_END));
    printf("YukinoXNU: AUD SPK TFA L rc=%d err=%d w=%u sys=%04x/%04x gain=%04x flags=%04x/%04x; R rc=%d err=%d w=%u sys=%04x/%04x gain=%04x flags=%04x/%04x\n",
        lrc, l.error, l.writes, l.sys0, l.sys1, l.gain, l.flags0, l.flags1,
        rrc, r.error, r.writes, r.sys0, r.sys1, r.gain, r.flags0, r.flags1);
    if (afe || (lrc && rrc)) {
        printf("YukinoXNU: AUD SPK not ready; speaker left silent\n");
        return;
    }
    if (speaker.level >= 3) {
        for (unsigned round = 0; round < 2; round++) {
            speaker_beep("L", 32, 1);
            speaker_beep("R", 48, 2);
            speaker_beep("LR", 64, 3);
            delay(2000000);
        }
    }
    __atomic_store_n(&speaker_ready, 1, __ATOMIC_RELEASE);
    printf("YukinoXNU: AUD SPK sink ready: /dev/redwood-audio 48 kHz s16 stereo, full scale\n");
    /* Underrun watchdog, as on xaga: 300 ms without a write silences and
     * stops the loop; the next write starts it again from its beginning. */
    for (;;) {
        uint64_t age = 0, deadline = 0;
        unsigned stopped = 0;
        unsigned long long frames = 0, starts = 0, lates = 0;
        clock_interval_to_deadline(50U, NSEC_PER_MSEC, &deadline);
        (void)assert_wait_deadline((event_t)&speaker_ready, THREAD_UNINT, deadline);
        thread_block(THREAD_CONTINUE_NULL);
        lck_mtx_lock(speaker.lock);
        if (speaker.running) {
            absolutetime_to_nanoseconds(
                mach_absolute_time() - speaker.last_write, &age);
            if (age > AUDIO_UNDERRUN_NS) {
                speaker_dl1(0);
                pearl_audio_loop_clear(speaker.loop, PEARL_AUDIO_DL1_FRAMES);
                speaker.write_index = 0;
                speaker.stops++;
                stopped = 1;
                frames = speaker.frames_in;
                starts = speaker.starts;
                lates = speaker.lates;
            }
        }
        lck_mtx_unlock(speaker.lock);
        if (stopped)
            printf("YukinoXNU: AUD SPK stream idle: %llu frames in, %llu starts, %llu late\n",
                frames, starts, lates);
    }
}

int pearl_audio_sink_ready(void)
{
    return __atomic_load_n(&speaker_ready, __ATOMIC_ACQUIRE) != 0;
}

unsigned pearl_audio_sink_write(const short *pcm, unsigned frames,
                                unsigned *wait_us)
{
    unsigned late = 0, wait = 0, put = 0;
    uint64_t now;

    if (wait_us)
        *wait_us = 0;
    if (!pearl_audio_sink_ready() || !pcm || !frames)
        return 0;
    if (frames > AUDIO_SINK_CHUNK)
        frames = AUDIO_SINK_CHUNK;
    lck_mtx_lock(speaker.lock);
    now = mach_absolute_time();
    if (!speaker.running) {
        speaker.queued = 0;
        speaker.write_index = 0;
    } else {
        unsigned long long played = speaker_played(now);
        wait = pearl_audio_pace(speaker.queued, frames, played, &late);
        if (late) {
            /* The DMA caught up: write just ahead of it, silence between. */
            unsigned at = (unsigned)(played % PEARL_AUDIO_DL1_FRAMES);
            for (unsigned i = 0; i < PEARL_AUDIO_PACE_LEAD; i++) {
                unsigned f = (at + i) % PEARL_AUDIO_DL1_FRAMES;
                speaker.loop[f] = 0;
            }
            speaker.queued = played + PEARL_AUDIO_PACE_LEAD;
            speaker.write_index =
                (unsigned)(speaker.queued % PEARL_AUDIO_DL1_FRAMES);
            speaker.lates++;
            wait = 0;
        }
    }
    if (!wait) {
        put = pearl_audio_loop_put(speaker.loop, PEARL_AUDIO_DL1_FRAMES,
                                   &speaker.write_index, pcm, frames);
        speaker.queued += put;
        speaker.frames_in += put;
        speaker.last_write = now;
        if (!speaker.running) {
            speaker.start = mach_absolute_time();
            speaker_dl1(1);
            speaker.starts++;
        }
    }
    lck_mtx_unlock(speaker.lock);
    if (wait_us)
        *wait_us = wait;
    return put;
}

static void audio_speaker_start(unsigned level, int result, int prereq,
                                const struct lk_gpio_io *gpio,
                                const struct pearl_audio_io *io,
                                const struct pearl_audio_report *report)
{
    thread_t thread;
    if (result != 0 || prereq != 0 || report->pd_ack != 3U ||
        report->pd_sram_pdn || !report->afe_valid ||
        !report->i2s3_pins_on || !hardware.afe) {
        printf("YukinoXNU: AUD SPK skipped result=%d prereq=%d ack=%u sram_pdn=%u afe=%u pins=%u\n",
            result, prereq, report->pd_ack, report->pd_sram_pdn,
            report->afe_valid, report->i2s3_pins_on);
        return;
    }
    speaker.gpio = *gpio;
    speaker.io = *io;
    speaker.level = level;
    if (kernel_thread_start(speaker_thread, NULL, &thread) != KERN_SUCCESS) {
        printf("YukinoXNU: AUD SPK thread start failed\n");
        return;
    }
    thread_deallocate(thread);
    printf("YukinoXNU: AUD SPK stage %u started (%s)\n", level,
        level >= 3 ? "test beeps L/R/LR x2 at -18 dBFS" : "silent sink");
}

void pearl_audio_probe_present(void)
{
    static unsigned started;
    lk_u32 enabled = 0;
    DTEntry node;
    const void *value;
    unsigned size;

    /* vcputc calls yukino_console_present() from the very first newline, long
     * before IOKit exists. yukino_i2c_open() allocates an IOLock, so the probe
     * must wait for the first iOS graphics frame exactly like DISP D0. */
    if (!yukino_console_graphics_active())
        return;
    if (__atomic_exchange_n(&started, 1, __ATOMIC_ACQ_REL))
        return;
    /* Board gate: the same live-FDT compatible node the power/backlight
     * adapters require. Never probe an unrelated device tree. */
    if (SecureDTLookupEntry(NULL, "/yukino-power", &node) != kSuccess ||
        SecureDTGetProperty(node, "compatible", &value, &size) != kSuccess ||
        size != sizeof("xiaomi,pearl-power") ||
        memcmp(value, "xiaomi,pearl-power", size))
        return;
    if (!PE_parse_boot_argn("audio-probe", &enabled, sizeof(enabled)) ||
        enabled < 1 || enabled > 3)
        return;

    hardware.clock = ml_io_map(PEARL_AUDIO_CLOCK_BASE, AUDIO_PAGE_BYTES);
    hardware.gpio = ml_io_map(AUDIO_GPIO_BASE, AUDIO_PAGE_BYTES);
    hardware.spm = ml_io_map(PEARL_AUDIO_SPM_BASE, AUDIO_PAGE_BYTES);
    hardware.afe = ml_io_map(PEARL_AUDIO_AFE_BASE, AUDIO_AFE_BYTES);
    if (!hardware.clock || !hardware.gpio) {
        printf("YukinoXNU: AUD clock/GPIO mapping failed\n");
        return;
    }
    if (yukino_i2c_open(2, AUDIO_I2C6_BASE, 0, 0, AUDIO_I2C6_SCL,
                        AUDIO_I2C6_SDA, 1, &hardware.bus)) {
        printf("YukinoXNU: AUD inherited i2c6 unavailable\n");
        return;
    }
    hardware.bus_open = 1;

    struct lk_gpio_io gpio = {(void *)hardware.gpio, gpio_read32, gpio_write32,
        NULL};
    struct pearl_audio_io io = {&hardware, audio_read32, clock_write32,
        audio_transfer, audio_delay_us, afe_write32};
    struct pearl_audio_report report;
    int result = pearl_audio_probe(&gpio, &io, &report);
    int prereq = pearl_audio_prereq(&gpio, &io, &report);
    g_audio_diag.probed = 1;
    g_audio_diag.probe_rc = result;
    g_audio_diag.prereq_rc = prereq;
    g_audio_diag.report = report;

    printf("YukinoXNU: AUD probe result=%d clock=%08x>%08x enabled=%u reset=%u attempts=%u gpio=%u/%u\n",
        result, report.clock_before, report.clock_after, report.clock_enabled,
        report.reset_snapshot_valid, report.attempts,
        report.reset_before.mode, report.reset_after.mode);
    printf("YukinoXNU: AUD TFA L id=%04x rev=%02x(%s) err=%d valid=%u; R id=%04x rev=%02x(%s) err=%d valid=%u\n",
        report.left_id, report.left_id & 0xffU, tfa_name(report.left_id),
        report.left_error, report.left_valid,
        report.right_id, report.right_id & 0xffU, tfa_name(report.right_id),
        report.right_error, report.right_valid);
    printf("YukinoXNU: AUD prereq rc=%d pd=%08x ack=%u pwr=%02x sram=%u/%u afe=%08x/%08x/%08x i2s3=%08x pins=%u/%u/%u on=%u\n",
        prereq, report.pd_status, report.pd_ack, report.pd_power_bits,
        report.pd_sram_pdn, report.pd_sram_ack, report.afe_gate0,
        report.afe_gate1, report.afe_gate2, report.afe_i2s3,
        report.i2s3_mode[0], report.i2s3_mode[1], report.i2s3_mode[2],
        report.i2s3_pins_on);
    /* 3.5mm headset codec: MT6368 on SPMI USID 5. Read-only HWCID plus the
     * accdet ID/revision registers; no PMIC write and no jack state claim. */
    unsigned char hwcid = 0, ana_id = 0, dig_id = 0, ana_rev = 0, dig_rev = 0;
    int hw_rc = yukino_pmif_read(5, 0x0008, &hwcid);
    int a_rc = yukino_pmif_read(5, 0x2680, &ana_id);
    int d_rc = yukino_pmif_read(5, 0x2681, &dig_id);
    int ar_rc = yukino_pmif_read(5, 0x2682, &ana_rev);
    int dr_rc = yukino_pmif_read(5, 0x2683, &dig_rev);
    printf("YukinoXNU: AUD MT6368 hwcid=%02x rc=%d accdet id=%02x/%02x rev=%02x/%02x rc=%d/%d/%d/%d\n",
        hwcid, hw_rc, ana_id, dig_id, ana_rev, dig_rev, a_rc, d_rc, ar_rc,
        dr_rc);
    if (report.clock_error || report.reset_error || report.left_error ||
        report.right_error)
        yukino_i2c_diagnostic(&hardware.bus);
    printf("YukinoXNU: AUD %s; AFE/I2S3 read-only snapshot, test tone not started\n",
        result == 0 ? "TFA98xx pair identified"
                    : "speaker amplifier not fully identified");
    if (enabled >= 2)
        audio_speaker_start(enabled, result, prereq, &gpio, &io, &report);
}

void pearl_audio_shell(const char *args, void (*out)(const char *))
{
    if (!out)
        return;
    while (args && *args == ' ')
        args++;
    if (args && !strcmp(args, "beep")) {
        if (!pearl_audio_sink_ready()) {
            out("ERR speaker not ready\n");
            return;
        }
        lck_mtx_lock(speaker.lock);
        speaker_beep("L", 64, 1);
        speaker_beep("R", 96, 2);
        speaker_beep("LR", 128, 3);
        lck_mtx_unlock(speaker.lock);
        out("OK beep L/R/LR played\n");
        return;
    }
    if (args && (!strcmp(args, "sw 0") || !strcmp(args, "sw 1"))) {
        unsigned val = (args[3] == '1') ? 1U : 0U;
        int rc = lk_mtk_gpio_output(&speaker.gpio, PEARL_AUDIO_SPK_SW_PIN, val);
        char b[64];
        snprintf(b, sizeof(b), "OK spk-sw GPIO160=%u rc=%d\n", val, rc);
        out(b);
        return;
    }
    if (args && !strncmp(args, "tfa ", 4)) {
        unsigned addr = 0, reg = 0, val = 0;
        const char *q = args + 4;
        char *e1 = NULL, *e2 = NULL;
        addr = (unsigned)strtoul(q, &e1, 16);
        if (e1 && *e1 == ' ') reg = (unsigned)strtoul(e1 + 1, &e2, 16);
        if (e2 && *e2 == ' ') val = (unsigned)strtoul(e2 + 1, NULL, 16);
        unsigned char pkt[3] = { (unsigned char)reg, (unsigned char)(val >> 8), (unsigned char)val };
        int rc = speaker.io.transfer ? speaker.io.transfer(speaker.io.context, addr, pkt, 3, 0, 0) : -1;
        char b[80];
        snprintf(b, sizeof(b), "OK tfa 0x%02x reg 0x%02x = 0x%04x rc=%d\n", addr, reg, val, rc);
        out(b);
        return;
    }
    char buf[256], hal_buf[96];
    extern void pearl_audio_hal_status(char *, size_t) __attribute__((weak));
    if (pearl_audio_hal_status)
        pearl_audio_hal_status(hal_buf, sizeof(hal_buf));
    else
        snprintf(hal_buf, sizeof(hal_buf), "hal=none");
    snprintf(buf, sizeof(buf),
        "audio probed=%u ready=%u running=%u level=%u %s\n",
        g_audio_diag.probed, pearl_audio_sink_ready(), speaker.running,
        speaker.level, hal_buf);
    out(buf);
    snprintf(buf, sizeof(buf),
        "  probe=%d prereq=%d pd_ack=%u sram_pdn=%u afe_valid=%u pins=%u/%u/%u(on=%u) L=%04x(err=%d) R=%04x(err=%d)\n",
        g_audio_diag.probe_rc, g_audio_diag.prereq_rc,
        g_audio_diag.report.pd_ack, g_audio_diag.report.pd_sram_pdn,
        g_audio_diag.report.afe_valid,
        g_audio_diag.report.i2s3_mode[0], g_audio_diag.report.i2s3_mode[1],
        g_audio_diag.report.i2s3_mode[2], g_audio_diag.report.i2s3_pins_on,
        g_audio_diag.report.left_id, g_audio_diag.report.left_error,
        g_audio_diag.report.right_id, g_audio_diag.report.right_error);
    out(buf);
    snprintf(buf, sizeof(buf),
        "  spk afe=%d L=%d(sys=%04x/%04x flg=%04x/%04x) R=%d(sys=%04x/%04x flg=%04x/%04x) frames=%llu starts=%llu stops=%llu lates=%llu\n",
        g_audio_diag.afe_rc, g_audio_diag.lrc,
        g_audio_diag.left.sys0, g_audio_diag.left.sys1,
        g_audio_diag.left.flags0, g_audio_diag.left.flags1,
        g_audio_diag.rrc,
        g_audio_diag.right.sys0, g_audio_diag.right.sys1,
        g_audio_diag.right.flags0, g_audio_diag.right.flags1,
        speaker.frames_in, speaker.starts, speaker.stops, speaker.lates);
    out(buf);
}
