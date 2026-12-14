/* SPDX-License-Identifier: MIT */
/*
 * Pearl LRA Haptic Driver: Awinic AW86927 on MT6896 I2C1 (0x11d00000, addr 0x5a)
 * Reset GPIO: GPIO117 (0x75), IRQ GPIO: GPIO127 (0x7f), f0_pre = 170.0 Hz.
 *
 * Exposes /dev/redwood-haptic and /dev/pearl-haptic with the finite RAM-tap
 * ioctl ABI (XAGA_HAPTIC_GET_CAPS / XAGA_HAPTIC_SUBMIT) and a serial console
 * command `PEARL> haptic [tap|1|2|3|probe]` for live hardware verification.
 */
#include <lk/xnu_power.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <miscfs/devfs/devfs.h>

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern void delay(int);

/* ---- Hardware addresses (Pearl live.dts + mt6895.dtsi) ----------------- */
#define HAPTIC_I2C_SLOT       3U
#define HAPTIC_I2C1_BASE      0x11d00000U
#define HAPTIC_I2C1_CLK       0x11d07000U
#define HAPTIC_I2C1_CLK_GATE  0U
#define HAPTIC_I2C1_SCL       8U
#define HAPTIC_I2C1_SDA       9U
#define HAPTIC_I2C1_FUNC      1U
#define HAPTIC_GPIO_BASE      0x10005000U
#define HAPTIC_RESET_PIN      117U /* 0x75 */
#define HAPTIC_AW_ADDR        0x5aU

/* ---- AW86927 registers ------------------------------------------------- */
#define AW_RSTCFG             0x00U
#define AW_SYSST              0x01U
#define AW_SYSINT             0x02U
#define AW_SYSINTM            0x03U
#define AW_PLAYCFG1           0x06U
#define AW_PLAYCFG2           0x07U
#define AW_PLAYCFG3           0x08U
#define AW_PLAYCFG4           0x09U
#define AW_WAVCFG1            0x0aU
#define AW_WAVCFG2            0x0bU
#define AW_WAVCFG9            0x12U
#define AW_CONTCFG1           0x18U
#define AW_CONTCFG3           0x1aU
#define AW_CONTCFG5           0x1cU
#define AW_CONTCFG6           0x1dU
#define AW_CONTCFG7           0x1eU
#define AW_CONTCFG9           0x20U
#define AW_CONTCFG10          0x21U
#define AW_BASEADDRH          0x2dU
#define AW_BASEADDRL          0x2eU
#define AW_RTPCFG3            0x2fU
#define AW_RTPCFG4            0x30U
#define AW_RTPCFG5            0x31U
#define AW_GLBRD5             0x3fU
#define AW_RAMADDRH           0x40U
#define AW_RAMADDRL           0x41U
#define AW_RAMDATA            0x42U
#define AW_SYSCTRL3           0x45U
#define AW_SYSCTRL4           0x46U
#define AW_BSTCFG1            0x47U
#define AW_BSTCFG2            0x48U
#define AW_DETCFG1            0x4cU
#define AW_DETCFG2            0x4eU
#define AW_TMCFG              0x5bU
#define AW_ANACFG11           0x71U
#define AW_ANACFG12           0x72U
#define AW_ANACFG14           0x74U
#define AW_ANACFG15           0x75U
#define AW_TRIMCFG5           0x79U
#define AW_CHIPIDH            0x57U
#define AW_CHIPIDL            0x58U
#define AW_CHIPID_927         0x9270U
#define AW_SYSINT_FAULTS      0xe6U /* BST_SC | BST_OV | UVL | OC | OT */

#define HAPTIC_RAM_BASE       0x0800U
#define HAPTIC_MAX_PLAY_MS    300U
#define HAPTIC_COOLDOWN_MS    250U
#define HAPTIC_DEFAULT_GAIN   0x80U
#define HAPTIC_VMAX           0x53U /* Pearl live.dts aw86927_vib_bst_vol_ram */
#define HAPTIC_TRIM_LRA       0x0aU /* Pearl live calibrated trim_lra (f0=171.7Hz) */

/* ---- Shared SLNeko/Xaga finite RAM-tap ioctl ABI ----------------------- */
#define XAGA_HAPTIC_ABI_VERSION     1U
#define XAGA_HAPTIC_GET_CAPS        0x40204871UL
#define XAGA_HAPTIC_SUBMIT          0xc0104872UL
#define XAGA_HAPTIC_CAP_ASYNC       0x01U
#define XAGA_HAPTIC_CAP_FINITE_RAM  0x02U
#define XAGA_HAPTIC_CAP_VENDOR_FW   0x04U
#define XAGA_HAPTIC_CAP_NO_BOOST    0x08U
#define XAGA_HAPTIC_CAP_DIAGNOSTICS 0x10U
#define XAGA_HAPTIC_REQUIRED_CAPS   0x1fU

struct xaga_haptic_caps {
    uint32_t abi_version, flags, max_frame_bytes, peak_threshold;
    uint32_t requested_pulse_ms, cooldown_ms, gain, wave_index;
};

struct xaga_haptic_request {
    uint32_t abi_version, peak, sequence, reserved;
};

/* ---- Driver state ------------------------------------------------------ */
static struct lk_power_bus haptic_bus;
static vm_offset_t haptic_gpio;
static lck_grp_t *haptic_lck_grp;
static lck_mtx_t *haptic_lock;

static int g_bus_open;
static int g_probed;
static int g_ready;
static int g_broken;
static int g_ram_ok;
static int g_boost_en = 1; /* Pearl stock haptic.ko uses BST boost mode (PLAYCFG1=0xD3) */
static uint16_t g_chip_id;
static uint8_t g_last_sysint;
static uint32_t g_last_states;
static uint32_t g_last_play_ms;
static uint32_t g_plays;
static uint32_t g_faults;
static uint32_t g_sequence;
static uint64_t g_last_submit_ms;
static char g_last_err[48] = "none";

/* Async worker queue (RAM tap + continuous drive with deadline auto-stop) */
static int g_worker_started;
static int g_pending_valid;
static unsigned g_pending_mode; /* 0=stop, 1=tap, 2=cont */
static unsigned g_pending_wave;
static unsigned g_pending_gain;
static unsigned g_pending_dur_ms;
static uint32_t g_pending_seq;
static int g_cont_active;
static uint64_t g_cont_deadline_ms;
static uint64_t g_last_fast_ms;

/* 32-entry quarter-to-full sine LUT in [-127, 127] */
static const int8_t sin32[32] = {
    0,   25,  49,  71,  90,  106, 117, 125,
    127, 125, 117, 106, 90,  71,  49,  25,
    0,  -25, -49, -71, -90, -106,-117,-125,
   -127,-125,-117,-106,-90, -71, -49, -25
};

/* Built-in 170 Hz LRA RAM waveform table (3 waveforms, ~1.4 KiB) */
#define WF_CYC_SAMPLES   140U /* 24000 Hz / 171.4 Hz (Pearl LRA f0 ~171.7 Hz) */
#define WF_BRAKE_SAMPLES (WF_CYC_SAMPLES / 2U) /* 0.5-cycle reverse-phase active brake */
#define WF1_SAMPLES      ((WF_CYC_SAMPLES * 3U) / 2U + WF_BRAKE_SAMPLES) /* ~11.7 ms crisp tap */
#define WF2_SAMPLES      (WF_CYC_SAMPLES * 2U + WF_BRAKE_SAMPLES)        /* ~14.6 ms firm thud */
#define WF3_SAMPLES      (WF_CYC_SAMPLES + WF_BRAKE_SAMPLES)             /* ~8.8 ms light click */
#define WF_HDR_BYTES   (1U + 3U * 4U)
#define WF_TOTAL_BYTES (WF_HDR_BYTES + WF1_SAMPLES + WF2_SAMPLES + WF3_SAMPLES)
static uint8_t g_ram_image[WF_TOTAL_BYTES];

static uint64_t
haptic_now_ms(void)
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

static void
haptic_sleep_ms(unsigned ms)
{
    if (!ms)
        return;
    uint64_t deadline = 0;
    clock_interval_to_deadline(ms, 1000000U, &deadline);
    (void)assert_wait_deadline((event_t)&g_worker_started, THREAD_UNINT, deadline);
    thread_block(THREAD_CONTINUE_NULL);
}

static void
haptic_set_err(const char *msg)
{
    if (!msg)
        msg = "err";
    strlcpy(g_last_err, msg, sizeof(g_last_err));
}

static void
haptic_gpio_reset(int high)
{
    if (!haptic_gpio)
        return;
    unsigned pin = HAPTIC_RESET_PIN;
    unsigned group = pin / 32U;
    uint32_t bit = 1U << (pin % 32U);
    volatile uint32_t *mode_reg = (volatile uint32_t *)(haptic_gpio + 0x300U + (pin / 8U) * 16U);
    unsigned shift = (pin % 8U) * 4U;
    *mode_reg = (*mode_reg & ~(15U << shift)); /* mode 0 = GPIO */
    *(volatile uint32_t *)(haptic_gpio + 0x004U + group * 16U) = bit; /* DIR_SET = output */
    *(volatile uint32_t *)(haptic_gpio + (high ? 0x104U : 0x108U) + group * 16U) = bit;
    __asm__ volatile("dsb sy" ::: "memory");
}

static int
aw_read(uint8_t reg, uint8_t *buf, unsigned len)
{
    if (!g_bus_open || !buf || !len || len > 16U)
        return -1;
    return haptic_bus.transfer(haptic_bus.context, HAPTIC_AW_ADDR, &reg, 1, buf, len);
}

static int
aw_write(uint8_t reg, const uint8_t *buf, unsigned len)
{
    uint8_t tx[17];
    if (!g_bus_open || !buf || !len || len > 16U)
        return -1;
    tx[0] = reg;
    memcpy(tx + 1, buf, len);
    return haptic_bus.transfer(haptic_bus.context, HAPTIC_AW_ADDR, tx, len + 1U, NULL, 0);
}

static int
aw_put(uint8_t reg, uint8_t val)
{
    uint8_t rb = 0;
    if (aw_write(reg, &val, 1)) {
        haptic_set_err("i2c-write");
        return -1;
    }
    if (aw_read(reg, &rb, 1)) {
        haptic_set_err("i2c-readback");
        return -1;
    }
    if (rb != val) {
        haptic_set_err("reg-mismatch");
        return -1;
    }
    return 0;
}

static int
aw_rmw(uint8_t reg, uint8_t clear_mask, uint8_t set_bits)
{
    uint8_t cur = 0;
    if (aw_read(reg, &cur, 1)) {
        haptic_set_err("i2c-rmw-read");
        return -1;
    }
    uint8_t next = (uint8_t)((cur & (uint8_t)~clear_mask) | (set_bits & clear_mask));
    if (aw_write(reg, &next, 1)) {
        haptic_set_err("i2c-rmw-write");
        return -1;
    }
    return 0;
}

static int aw_wait_standby(unsigned max_ms);

static int
aw_haptic_stop(void)
{
    uint8_t st = 0xffU;
    if (aw_read(AW_GLBRD5, &st, 1)) {
        haptic_set_err("stop-glbrd5");
        return -1;
    }
    if ((st & 0x0fU) != 0U) {
        uint8_t stop = 0x02U;
        if (aw_write(AW_PLAYCFG4, &stop, 1)) {
            haptic_set_err("stop-write");
            return -1;
        }
    }
    return aw_wait_standby(150U);
}

static int
aw_healthy(void)
{
    uint8_t flg = 0;
    if (aw_read(AW_SYSINT, &flg, 1)) {
        haptic_set_err("sysint-read");
        return -1;
    }
    g_last_sysint = flg;
    if (flg & AW_SYSINT_FAULTS) {
        g_faults++;
        g_broken = 1;
        g_ready = 0;
        haptic_set_err("hw-fault");
        haptic_gpio_reset(0);
        printf("YukinoXNU: PEARL haptic fault sysint=0x%02x -> reset\n", flg);
        return -1;
    }
    return 0;
}

static int
aw_wait_standby(unsigned max_ms)
{
    uint32_t seen = 0;
    for (unsigned elapsed = 0; elapsed <= max_ms; elapsed += 2U) {
        uint8_t st = 0xffU;
        if (aw_read(AW_GLBRD5, &st, 1)) {
            g_last_states = seen;
            haptic_set_err("glbrd5-read");
            return -1;
        }
        seen |= 1U << (st & 0x0fU);
        if ((st & 0x0fU) == 0U) {
            g_last_states = seen;
            return 0;
        }
        haptic_sleep_ms(2U);
    }
    g_last_states = seen;
    return -1;
}

static void
build_wave_pcm(uint8_t *dst, unsigned count, unsigned peak_scale)
{
    unsigned drive_count = count > WF_BRAKE_SAMPLES ? count - WF_BRAKE_SAMPLES : count;
    unsigned ramp_in = WF_CYC_SAMPLES / 4U;
    unsigned brake_scale = (peak_scale * 55U) / 100U;
    for (unsigned i = 0; i < count; ++i) {
        unsigned phase = ((i % WF_CYC_SAMPLES) * 32U) / WF_CYC_SAMPLES;
        int32_t s = sin32[phase & 31U];
        unsigned env;
        if (i < drive_count) {
            env = (i < ramp_in) ? (peak_scale * (i + 1U)) / ramp_in : peak_scale;
        } else {
            s = -s;
            env = brake_scale;
        }
        int32_t v = (s * (int32_t)env) / 128;
        if (v > 127) v = 127;
        if (v < -127) v = -127;
        dst[i] = (uint8_t)(int8_t)v;
    }
}

static void
build_ram_image(void)
{
    unsigned off1 = WF_HDR_BYTES;
    unsigned off2 = off1 + WF1_SAMPLES;
    unsigned off3 = off2 + WF2_SAMPLES;

    unsigned s1 = HAPTIC_RAM_BASE + off1, e1 = s1 + WF1_SAMPLES - 1U;
    unsigned s2 = HAPTIC_RAM_BASE + off2, e2 = s2 + WF2_SAMPLES - 1U;
    unsigned s3 = HAPTIC_RAM_BASE + off3, e3 = s3 + WF3_SAMPLES - 1U;

    g_ram_image[0] = 0x85U; /* AW86927 RAM header magic (verified from Pearl aw8697_haptic.bin) */
    g_ram_image[1] = (uint8_t)(s1 >> 8); g_ram_image[2] = (uint8_t)s1;
    g_ram_image[3] = (uint8_t)(e1 >> 8); g_ram_image[4] = (uint8_t)e1;
    g_ram_image[5] = (uint8_t)(s2 >> 8); g_ram_image[6] = (uint8_t)s2;
    g_ram_image[7] = (uint8_t)(e2 >> 8); g_ram_image[8] = (uint8_t)e2;
    g_ram_image[9] = (uint8_t)(s3 >> 8); g_ram_image[10] = (uint8_t)s3;
    g_ram_image[11] = (uint8_t)(e3 >> 8); g_ram_image[12] = (uint8_t)e3;

    build_wave_pcm(g_ram_image + off1, WF1_SAMPLES, 112U);
    build_wave_pcm(g_ram_image + off2, WF2_SAMPLES, 122U);
    build_wave_pcm(g_ram_image + off3, WF3_SAMPLES, 102U);
}

static int
aw_load_ram(void)
{
    uint8_t addr[2] = { (uint8_t)(HAPTIC_RAM_BASE >> 8), (uint8_t)HAPTIC_RAM_BASE };
    uint8_t rb[8];

    build_ram_image();
    if (aw_haptic_stop() || aw_rmw(AW_SYSCTRL3, 0x04U, 0x04U))
        return -1;
    if (aw_rmw(AW_BASEADDRH, 0x1fU, addr[0]) || aw_put(AW_BASEADDRL, addr[1]) ||
        aw_rmw(AW_RAMADDRH, 0x1fU, addr[0]) || aw_put(AW_RAMADDRL, addr[1]) ||
        aw_put(AW_RTPCFG3, 0x46U) || aw_put(AW_RTPCFG4, 0x00U) || aw_put(AW_RTPCFG5, 0x00U)) {
        (void)aw_rmw(AW_SYSCTRL3, 0x04U, 0x00U);
        haptic_set_err("ram-addr");
        return -1;
    }
    for (unsigned at = 0; at < WF_TOTAL_BYTES; at += 8U) {
        unsigned n = WF_TOTAL_BYTES - at < 8U ? WF_TOTAL_BYTES - at : 8U;
        if (aw_write(AW_RAMDATA, g_ram_image + at, n)) {
            (void)aw_rmw(AW_SYSCTRL3, 0x04U, 0x00U);
            haptic_set_err("ram-write");
            return -1;
        }
    }
    if (aw_rmw(AW_RAMADDRH, 0x1fU, addr[0]) || aw_put(AW_RAMADDRL, addr[1])) {
        (void)aw_rmw(AW_SYSCTRL3, 0x04U, 0x00U);
        haptic_set_err("ram-rewind");
        return -1;
    }
    for (unsigned at = 0; at < WF_TOTAL_BYTES; at += 8U) {
        unsigned n = WF_TOTAL_BYTES - at < 8U ? WF_TOTAL_BYTES - at : 8U;
        if (aw_read(AW_RAMDATA, rb, n) || memcmp(rb, g_ram_image + at, n) != 0) {
            (void)aw_rmw(AW_SYSCTRL3, 0x04U, 0x00U);
            haptic_set_err("ram-verify");
            return -1;
        }
    }
    if (aw_rmw(AW_SYSCTRL3, 0x04U, 0x00U))
        return -1;
    g_ram_ok = 1;
    return aw_healthy();
}

static int
pearl_haptic_probe_locked(void)
{
    g_probed = 1;
    g_ready = 0;
    g_broken = 0;
    g_ram_ok = 0;
    g_chip_id = 0;
    haptic_set_err("none");

    if (!haptic_gpio)
        haptic_gpio = ml_io_map(HAPTIC_GPIO_BASE, 0x1000U);
    if (!haptic_gpio) {
        haptic_set_err("gpio-map");
        return -1;
    }

    if (!g_bus_open) {
        if (yukino_i2c_open(HAPTIC_I2C_SLOT, HAPTIC_I2C1_BASE,
                HAPTIC_I2C1_CLK, HAPTIC_I2C1_CLK_GATE,
                HAPTIC_I2C1_SCL, HAPTIC_I2C1_SDA, HAPTIC_I2C1_FUNC,
                &haptic_bus)) {
            haptic_set_err("i2c1-open");
            printf("YukinoXNU: PEARL haptic i2c1 open failed\n");
            return -1;
        }
        g_bus_open = 1;
    }

    /* Hardware reset pulse on GPIO117 */
    haptic_gpio_reset(0);
    delay(2000);
    haptic_gpio_reset(1);
    delay(5000);

    uint8_t id[2] = { 0, 0 };
    if (aw_read(AW_CHIPIDH, id, 2)) {
        haptic_set_err("id-read");
        printf("YukinoXNU: PEARL haptic AW86927 no ack at 0x%02x\n", HAPTIC_AW_ADDR);
        yukino_i2c_diagnostic(&haptic_bus);
        return -1;
    }
    g_chip_id = (uint16_t)(((uint16_t)id[0] << 8) | id[1]);
    if (g_chip_id != AW_CHIPID_927) {
        haptic_set_err("bad-chipid");
        printf("YukinoXNU: PEARL haptic unexpected chip id=0x%04x\n", g_chip_id);
        return -1;
    }

    /* Clear boot-up interrupt flags */
    (void)aw_read(AW_SYSINT, &g_last_sysint, 1);

    /* Follow Pearl stock haptic.ko aw86927_haptic_init sequence:
     * 1. SYSCTRL4 (0x46): 24 kHz RAM sample rate (bits[6:5]=0)
     * 2. Unlock TMCFG (0x5B=0x7D) for BSTCFG1/2, ANACFG11/12/14/15, CONTCFG/DETCFG2, TRIMCFG5
     * 3. Lock TMCFG (0x5B=0x00)
     * 4. SYSCTRL4 bit0=1, PLAYCFG1 vmax/boost, PLAYCFG3 clear bits 4 & 2, DETCFG1 clear bit 6 */
    if (aw_put(AW_SYSINTM, 0x59U) ||
        aw_rmw(AW_SYSCTRL4, 0x60U, 0x00U))
        return -1;

    uint8_t key = 0x7dU;
    if (aw_write(AW_TMCFG, &key, 1)) {
        haptic_set_err("tmcfg-open");
        return -1;
    }
    int init_rc = 0;
    if (aw_put(AW_BSTCFG1, 0x5aU) ||
        aw_rmw(AW_ANACFG11, 0x80U, 0x80U) ||
        aw_rmw(AW_ANACFG14, 0x80U, 0x80U) ||
        aw_rmw(AW_ANACFG15, 0x10U, 0x00U) ||
        aw_put(AW_BSTCFG2, 0xa0U) ||
        aw_rmw(AW_CONTCFG1, 0x40U, 0x00U) ||
        aw_put(AW_CONTCFG10, 0x02U) ||
        aw_put(AW_CONTCFG5, 0x58U) ||
        aw_rmw(AW_DETCFG2, 0x07U, 0x04U) ||
        aw_rmw(AW_ANACFG12, 0xf0U, 0x60U) ||
        aw_write(AW_TRIMCFG5, &(uint8_t){ HAPTIC_TRIM_LRA }, 1)) {
        init_rc = -1;
    }
    key = 0x00U;
    (void)aw_write(AW_TMCFG, &key, 1);
    if (init_rc)
        return -1;

    uint8_t playcfg1 = (uint8_t)((g_boost_en ? 0x80U : 0x00U) | HAPTIC_VMAX);
    if (aw_rmw(AW_SYSCTRL4, 0x01U, 0x01U) ||
        aw_put(AW_PLAYCFG1, playcfg1) ||
        aw_rmw(AW_PLAYCFG3, 0x17U, 0x00U) ||
        aw_rmw(AW_DETCFG1, 0x40U, 0x00U) ||
        aw_put(AW_CONTCFG3, 0x6aU) ||
        aw_put(AW_CONTCFG6, 0xffU) ||
        aw_put(AW_CONTCFG7, 0x07U))
        return -1;

    if (aw_healthy())
        return -1;
    if (aw_load_ram())
        return -1;

    g_ready = 1;
    printf("YukinoXNU: PEARL haptic AW86927 ready chip=0x%04x ram=%uB (3 waves, boost=%d vmax=0x%02x trim=0x%02x)\n",
        g_chip_id, (unsigned)WF_TOTAL_BYTES, g_boost_en, HAPTIC_VMAX, HAPTIC_TRIM_LRA);
    return 0;
}

static int
pearl_haptic_play_locked(unsigned wave, unsigned gain)
{
    if (!g_ready || g_broken)
        return -1;
    if (wave < 1U || wave > 3U)
        wave = 1U;
    if (gain < 0x10U)
        gain = 0x10U;
    if (gain > 0x80U)
        gain = 0x80U;

    uint64_t t0 = haptic_now_ms();
    uint8_t playcfg1 = (uint8_t)((g_boost_en ? 0x80U : 0x00U) | HAPTIC_VMAX);
    /* Matches Pearl stock aw86927_haptic_play_effect_seq:
     * stop -> seq/loop -> PLAYCFG3[1:0]=00 (RAM mode) -> PLAYCFG1 boost+vmax -> gain -> GO */
    if (aw_haptic_stop() ||
        aw_put(AW_WAVCFG1, (uint8_t)wave) ||
        aw_put(AW_WAVCFG2, 0x00U) ||
        aw_rmw(AW_WAVCFG9, 0xf0U, 0x00U) ||
        aw_rmw(AW_PLAYCFG3, 0x07U, 0x00U) ||
        aw_put(AW_PLAYCFG1, playcfg1) ||
        aw_put(AW_PLAYCFG2, (uint8_t)gain) ||
        aw_healthy()) {
        return -1;
    }

    uint8_t go = 0x01U;
    if (aw_write(AW_PLAYCFG4, &go, 1)) {
        haptic_set_err("go-write");
        return -1;
    }

    haptic_sleep_ms(4U);
    if (aw_wait_standby(HAPTIC_MAX_PLAY_MS)) {
        uint8_t stop = 0x02U;
        (void)aw_write(AW_PLAYCFG4, &stop, 1);
        (void)aw_wait_standby(50U);
    }
    g_last_play_ms = (uint32_t)(haptic_now_ms() - t0);
    if (aw_healthy())
        return -1;
    g_plays++;
    return 0;
}

static int
pearl_haptic_cont_locked(unsigned ms)
{
    if (!g_ready || g_broken)
        return -1;
    if (ms < 10U) ms = 10U;
    if (ms > 200U) ms = 200U;

    uint64_t t0 = haptic_now_ms();
    /* Matches Pearl stock aw86927_vibrator_work_routine CONT mode:
     * stop -> PLAYCFG3[1:0]=02 (CONT) -> PLAYCFG1 bit7=0 (VBAT) -> drv1/drv2/time -> GO */
    if (aw_haptic_stop() ||
        aw_rmw(AW_PLAYCFG3, 0x07U, 0x02U) ||
        aw_rmw(AW_PLAYCFG1, 0x80U, 0x00U) ||
        aw_put(AW_CONTCFG6, 0xffU) ||
        aw_put(AW_CONTCFG7, 0x07U) ||
        aw_put(AW_CONTCFG9, 0xffU) ||
        aw_healthy()) {
        return -1;
    }
    uint8_t go = 0x01U;
    if (aw_write(AW_PLAYCFG4, &go, 1)) {
        haptic_set_err("cont-go");
        return -1;
    }
    haptic_sleep_ms(ms);
    (void)aw_haptic_stop();
    g_last_play_ms = (uint32_t)(haptic_now_ms() - t0);
    if (aw_healthy())
        return -1;
    g_plays++;
    return 0;
}

static int
pearl_haptic_cont_start_locked(unsigned gain)
{
    if (!g_ready || g_broken)
        return -1;
    unsigned lvl = gain;
    if (lvl < 0x1cU) lvl = 0x1cU;
    if (lvl > 0x64U) lvl = 0x64U;
    unsigned drv2 = lvl >> 2;
    if (drv2 < 0x05U) drv2 = 0x05U;
    if (drv2 > 0x1cU) drv2 = 0x1cU;

    if (!g_cont_active) {
        if (aw_haptic_stop() ||
            aw_rmw(AW_PLAYCFG3, 0x07U, 0x02U) ||
            aw_rmw(AW_PLAYCFG1, 0x80U, 0x00U) ||
            aw_put(AW_CONTCFG6, (uint8_t)(0x80U | lvl)) ||
            aw_put(AW_CONTCFG7, (uint8_t)drv2) ||
            aw_put(AW_CONTCFG9, 0xffU) ||
            aw_healthy()) {
            return -1;
        }
        uint8_t go = 0x01U;
        if (aw_write(AW_PLAYCFG4, &go, 1)) {
            haptic_set_err("cont-go");
            return -1;
        }
        g_cont_active = 1;
        g_plays++;
    } else {
        (void)aw_put(AW_CONTCFG6, (uint8_t)(0x80U | lvl));
        (void)aw_put(AW_CONTCFG7, (uint8_t)drv2);
    }
    return 0;
}

static void
pearl_haptic_worker(void *arg, wait_result_t wait_result)
{
    (void)arg;
    (void)wait_result;

    for (;;) {
        lck_mtx_lock(haptic_lock);
        while (!g_pending_valid && !g_cont_active) {
            lck_mtx_sleep(haptic_lock, LCK_SLEEP_DEFAULT,
                (event_t)&g_pending_valid, THREAD_UNINT);
        }
        if (g_pending_valid) {
            unsigned mode = g_pending_mode;
            unsigned wave = g_pending_wave;
            unsigned gain = g_pending_gain;
            unsigned dur_ms = g_pending_dur_ms;
            g_pending_valid = 0;
            if (mode == 0U) {
                if (g_cont_active) {
                    (void)aw_haptic_stop();
                    g_cont_active = 0;
                    g_cont_deadline_ms = 0;
                }
            } else if (mode == 2U) {
                if (dur_ms < 40U) dur_ms = 40U;
                if (dur_ms > 250U) dur_ms = 250U;
                if (!pearl_haptic_cont_start_locked(gain))
                    g_cont_deadline_ms = haptic_now_ms() + dur_ms;
            } else {
                if (g_cont_active) {
                    (void)aw_haptic_stop();
                    g_cont_active = 0;
                    g_cont_deadline_ms = 0;
                }
                (void)pearl_haptic_play_locked(wave, gain);
            }
            lck_mtx_unlock(haptic_lock);
            continue;
        }
        if (g_cont_active) {
            uint64_t now = haptic_now_ms();
            if (now >= g_cont_deadline_ms) {
                (void)aw_haptic_stop();
                g_cont_active = 0;
                g_cont_deadline_ms = 0;
                lck_mtx_unlock(haptic_lock);
                continue;
            }
            lck_mtx_unlock(haptic_lock);
            haptic_sleep_ms(10U);
            continue;
        }
        lck_mtx_unlock(haptic_lock);
    }
}

/* ---- /dev/redwood-haptic & /dev/pearl-haptic cdevsw -------------------- */
static int
pearl_haptic_open(__unused dev_t dev, __unused int flags,
    __unused int devtype, __unused struct proc *p)
{
    return g_ready ? 0 : ENXIO;
}

static int
pearl_haptic_close(__unused dev_t dev, __unused int flags,
    __unused int devtype, __unused struct proc *p)
{
    return 0;
}

static int
pearl_haptic_queue(unsigned wave, unsigned gain, uint32_t *seq_out)
{
    if (!haptic_lock)
        return ENXIO;
    lck_mtx_lock(haptic_lock);
    if (!g_ready || g_broken) {
        lck_mtx_unlock(haptic_lock);
        return ENXIO;
    }
    uint64_t now = haptic_now_ms();
    if (g_pending_valid) {
        lck_mtx_unlock(haptic_lock);
        return EBUSY;
    }
    if (g_last_submit_ms && now >= g_last_submit_ms &&
        now - g_last_submit_ms < HAPTIC_COOLDOWN_MS) {
        lck_mtx_unlock(haptic_lock);
        return EAGAIN;
    }
    g_last_submit_ms = now;
    g_sequence++;
    if (!g_sequence)
        g_sequence = 1U;
    g_pending_mode = 1U;
    g_pending_wave = wave;
    g_pending_gain = gain;
    g_pending_dur_ms = 0;
    g_pending_seq = g_sequence;
    g_pending_valid = 1;
    if (seq_out)
        *seq_out = g_sequence;
    thread_wakeup((event_t)&g_pending_valid);
    lck_mtx_unlock(haptic_lock);
    return 0;
}

static int
pearl_haptic_cmd(unsigned mode, unsigned gain, unsigned dur_ms)
{
    if (!haptic_lock)
        return ENXIO;
    lck_mtx_lock(haptic_lock);
    if (!g_ready || g_broken) {
        lck_mtx_unlock(haptic_lock);
        return ENXIO;
    }
    uint64_t now = haptic_now_ms();
    if (mode == 1U) {
        if (g_last_fast_ms && now >= g_last_fast_ms && now - g_last_fast_ms < 16U) {
            lck_mtx_unlock(haptic_lock);
            return 0;
        }
        g_last_fast_ms = now;
        g_pending_wave = (gain >= 0x56U) ? 2U : (gain >= 0x36U) ? 1U : 3U;
    }
    g_pending_mode = mode;
    g_pending_gain = gain;
    g_pending_dur_ms = dur_ms;
    g_pending_valid = 1;
    thread_wakeup((event_t)&g_pending_valid);
    lck_mtx_unlock(haptic_lock);
    return 0;
}

static int
pearl_haptic_ioctl(__unused dev_t dev, u_long cmd, caddr_t data,
    __unused int fflag, __unused struct proc *p)
{
    if (cmd == XAGA_HAPTIC_GET_CAPS) {
        struct xaga_haptic_caps caps = {
            .abi_version = XAGA_HAPTIC_ABI_VERSION,
            .flags = XAGA_HAPTIC_REQUIRED_CAPS,
            .max_frame_bytes = 4096U,
            .peak_threshold = 256U,
            .requested_pulse_ms = 30U,
            .cooldown_ms = HAPTIC_COOLDOWN_MS,
            .gain = HAPTIC_DEFAULT_GAIN,
            .wave_index = 1U,
        };
        memcpy(data, &caps, sizeof(caps));
        return 0;
    }
    if (cmd == XAGA_HAPTIC_SUBMIT) {
        struct xaga_haptic_request req;
        memcpy(&req, data, sizeof(req));
        if (req.abi_version != XAGA_HAPTIC_ABI_VERSION ||
            req.peak == 0 || req.sequence != 0 || req.reserved != 0)
            return EINVAL;
        unsigned gain = HAPTIC_DEFAULT_GAIN;
        if (req.peak >= 12000U)
            gain = 0x70U;
        else if (req.peak >= 6000U)
            gain = 0x58U;
        uint32_t seq = 0;
        int err = pearl_haptic_queue(1U, gain, &seq);
        if (err)
            return err;
        req.sequence = seq;
        memcpy(data, &req, sizeof(req));
        return 0;
    }
    return ENOTTY;
}

static int
pearl_haptic_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
    /* Fast 4-byte control packet from PearlAudio.driver VirtualAudioDevice_Actuator:
     * { 0xA5, mode (0=stop, 1=tap, 2=cont), gain (0x18..0x80), dur_10ms } */
    if (uio_resid(uio) == 4) {
        uint8_t pkt[4];
        int err = uiomove((caddr_t)pkt, 4, uio);
        if (err)
            return err;
        if (pkt[0] == 0xA5U && pkt[1] <= 2U)
            return pearl_haptic_cmd(pkt[1], pkt[2], (unsigned)pkt[3] * 10U);
        return 0;
    }

    int16_t buf[256];
    uint32_t peak = 0;
    int error = 0;

    while (uio_resid(uio) > 0) {
        user_ssize_t n = uio_resid(uio);
        if (n > (user_ssize_t)sizeof(buf))
            n = (user_ssize_t)sizeof(buf);
        error = uiomove((caddr_t)buf, (int)n, uio);
        if (error)
            break;
        unsigned count = (unsigned)n / 2U;
        for (unsigned i = 0; i < count; ++i) {
            int32_t v = buf[i] < 0 ? -buf[i] : buf[i];
            if ((uint32_t)v > peak)
                peak = (uint32_t)v;
        }
    }
    if (!error && peak > 256U) {
        uint32_t seq = 0;
        (void)pearl_haptic_queue(1U, HAPTIC_DEFAULT_GAIN, &seq);
    }
    return error;
}

static const struct cdevsw pearl_haptic_cdevsw = {
    .d_open = pearl_haptic_open,
    .d_close = pearl_haptic_close,
    .d_read = eno_rdwrt,
    .d_write = pearl_haptic_write,
    .d_ioctl = pearl_haptic_ioctl,
    .d_stop = eno_stop,
    .d_reset = eno_reset,
    .d_select = eno_select,
    .d_mmap = eno_mmap,
    .d_strategy = eno_strat,
    .d_type = 0,
};

void
pearl_haptic_devfs_init(void)
{
    if (!haptic_lck_grp)
        haptic_lck_grp = lck_grp_alloc_init("pearl-haptic", LCK_GRP_ATTR_NULL);
    if (!haptic_lock && haptic_lck_grp)
        haptic_lock = lck_mtx_alloc_init(haptic_lck_grp, LCK_ATTR_NULL);
    if (!haptic_lock)
        return;

    lck_mtx_lock(haptic_lock);
    (void)pearl_haptic_probe_locked();
    lck_mtx_unlock(haptic_lock);

    if (!g_worker_started) {
        thread_t th = THREAD_NULL;
        if (kernel_thread_start(pearl_haptic_worker, NULL, &th) == KERN_SUCCESS) {
            thread_deallocate(th);
            g_worker_started = 1;
        }
    }

    int major = cdevsw_add(-1, &pearl_haptic_cdevsw);
    if (major < 0) {
        printf("YukinoXNU: PEARL haptic cdevsw_add failed (%d)\n", major);
        return;
    }
    void *n1 = devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT,
        GID_WHEEL, 0666, "redwood-haptic");
    void *n2 = devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT,
        GID_WHEEL, 0666, "pearl-haptic");
    printf("YukinoXNU: PEARL haptic dev major=%d /dev/redwood-haptic=%d /dev/pearl-haptic=%d ready=%d\n",
        major, n1 != NULL, n2 != NULL, g_ready);
}

static unsigned
parse_hex_or_dec(const char *s, unsigned fallback)
{
    if (!s || !*s)
        return fallback;
    unsigned base = 10U, val = 0U;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        base = 16U;
        s += 2;
    }
    if (!*s)
        return fallback;
    while (*s) {
        unsigned d;
        if (*s >= '0' && *s <= '9') d = (unsigned)(*s - '0');
        else if (base == 16U && *s >= 'a' && *s <= 'f') d = (unsigned)(*s - 'a' + 10);
        else if (base == 16U && *s >= 'A' && *s <= 'F') d = (unsigned)(*s - 'A' + 10);
        else break;
        val = val * base + d;
        s++;
    }
    return val;
}

void
pearl_haptic_shell(const char *args, void (*puts_fn)(const char *))
{
    char buf[256];
    if (!puts_fn)
        return;
    if (!haptic_lock) {
        puts_fn("ERR haptic not initialized\n");
        return;
    }

    if (args && !strcmp(args, "probe")) {
        lck_mtx_lock(haptic_lock);
        int rc = pearl_haptic_probe_locked();
        lck_mtx_unlock(haptic_lock);
        snprintf(buf, sizeof(buf), "%s chip=0x%04x ram=%d boost=%d err=%s\n",
            rc == 0 ? "OK" : "ERR", g_chip_id, g_ram_ok, g_boost_en, g_last_err);
        puts_fn(buf);
        return;
    }

    if (args && !strcmp(args, "boost")) {
        lck_mtx_lock(haptic_lock);
        g_boost_en = 1;
        lck_mtx_unlock(haptic_lock);
        puts_fn("OK boost=1 (PLAYCFG1=0xD3)\n");
        return;
    }

    if (args && !strcmp(args, "noboost")) {
        lck_mtx_lock(haptic_lock);
        g_boost_en = 0;
        lck_mtx_unlock(haptic_lock);
        puts_fn("OK boost=0 (PLAYCFG1=0x53)\n");
        return;
    }

    if (args && !strcmp(args, "regs")) {
        static const uint8_t regs[] = {
            0x01U, 0x02U, 0x03U, 0x06U, 0x07U, 0x08U, 0x0aU, 0x12U,
            0x18U, 0x1aU, 0x1cU, 0x1dU, 0x1eU, 0x2dU, 0x2eU, 0x2fU,
            0x3fU, 0x45U, 0x46U, 0x47U, 0x48U, 0x4cU, 0x57U, 0x58U,
            0x71U, 0x72U, 0x74U, 0x75U, 0x79U
        };
        lck_mtx_lock(haptic_lock);
        if (g_bus_open) {
            yukino_i2c_diagnostic(&haptic_bus);
            for (unsigned i = 0; i < sizeof(regs); ++i) {
                uint8_t v = 0;
                int r = aw_read(regs[i], &v, 1);
                snprintf(buf, sizeof(buf), "reg[0x%02x]=%s0x%02x%s",
                    regs[i], r ? "ERR:" : "", v, ((i & 7U) == 7U || i + 1U == sizeof(regs)) ? "\n" : " ");
                puts_fn(buf);
            }
        } else {
            puts_fn("ERR bus not open\n");
        }
        lck_mtx_unlock(haptic_lock);
        return;
    }

    if (args && !strncmp(args, "cont", 4)) {
        const char *sp = args + 4;
        while (*sp == ' ') sp++;
        unsigned ms = parse_hex_or_dec(sp, 50U);
        lck_mtx_lock(haptic_lock);
        int rc = pearl_haptic_cont_locked(ms);
        lck_mtx_unlock(haptic_lock);
        snprintf(buf, sizeof(buf),
            "%s cont ms=%u actual_ms=%u states=0x%x sysint=0x%02x plays=%u err=%s\n",
            rc == 0 ? "OK" : "ERR", ms, g_last_play_ms,
            g_last_states, g_last_sysint, g_plays, g_last_err);
        puts_fn(buf);
        return;
    }

    if (args && (!strncmp(args, "tap", 3) || args[0] == '1' || args[0] == '2' || args[0] == '3')) {
        unsigned wave = 1U;
        if (args[0] == '2') wave = 2U;
        else if (args[0] == '3') wave = 3U;
        const char *sp = args;
        while (*sp && *sp != ' ') sp++;
        while (*sp == ' ') sp++;
        unsigned gain = parse_hex_or_dec(sp, HAPTIC_DEFAULT_GAIN);

        lck_mtx_lock(haptic_lock);
        int rc = pearl_haptic_play_locked(wave, gain);
        lck_mtx_unlock(haptic_lock);
        snprintf(buf, sizeof(buf),
            "%s wave=%u gain=0x%02x boost=%d ms=%u states=0x%x sysint=0x%02x plays=%u err=%s\n",
            rc == 0 ? "OK" : "ERR", wave, gain, g_boost_en, g_last_play_ms,
            g_last_states, g_last_sysint, g_plays, g_last_err);
        puts_fn(buf);
        return;
    }

    snprintf(buf, sizeof(buf),
        "haptic probed=%d ready=%d broken=%d chip=0x%04x ram=%d boost=%d plays=%u faults=%u sysint=0x%02x last_ms=%u states=0x%x err=%s\n",
        g_probed, g_ready, g_broken, g_chip_id, g_ram_ok, g_boost_en, g_plays, g_faults,
        g_last_sysint, g_last_play_ms, g_last_states, g_last_err);
    puts_fn(buf);
}
