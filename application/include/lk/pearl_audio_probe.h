/* SPDX-License-Identifier: MIT */
#pragma once
#include <lk/gpio.h>
#include <lk/types.h>

/* Pearl speaker path facts from the live FDT and the vendor tfa98xx driver:
 *   - two TFA9874 on I2C6, 7-bit 0x34 (Left) and 0x35 (Right);
 *   - both share reset GPIO213 (vendor probe drives HIGH 10 ms then LOW);
 *   - register 0x03 is the revision register, 16-bit big-endian value, and
 *     0x74 identifies a TFA9874.
 * This first stage only gates I2C6 and reads the revision. It never touches
 * I2S3, the AFE, PD_AUDIO or the speaker switch, so it cannot make sound. */
#define PEARL_AUDIO_CLOCK_BASE 0x11282000U
#define PEARL_AUDIO_CLOCK_STATUS 0x00000e00U
#define PEARL_AUDIO_CLOCK_CLEAR 0x00000e04U
#define PEARL_AUDIO_CLOCK_GATE (1U << 1) /* IMP_IIC_WRAP_C main gate for I2C6 */
/* scpsys MT6895_POWER_DOMAIN_AUDIO: SPM 0x1c001000 + 0xe14. The always-on
 * status bits 31:30 are 3 when the domain is on; bit2/3 are PWR_ON and
 * PWR_ON_2ND, bit8 the SRAM power-down request, bit12 its ACK. */
#define PEARL_AUDIO_SPM_BASE 0x1c001000U
#define PEARL_AUDIO_PD_OFFSET 0x00000e14U
#define PEARL_AUDIO_PD_ACK_MASK 0xc0000000U
#define PEARL_AUDIO_PD_ACK_ON 0xc0000000U
#define PEARL_AUDIO_PD_SRAM_PDN (1U << 8)
#define PEARL_AUDIO_PD_SRAM_ACK (1U << 12)
/* AFE 0x1e100000: gate banks 0/4/8 (I2S3 BCLK is gate2 bit9) and I2S3_CON. */
#define PEARL_AUDIO_AFE_BASE 0x1e100000U
#define PEARL_AUDIO_AFE_I2S3_CON 0x00000040U
#define PEARL_AUDIO_I2S3_BCLK_SHIFT 9U
#define PEARL_AUDIO_I2S3_PINS 3U
#define PEARL_AUDIO_RESET_PIN 213U
#define PEARL_AUDIO_TFA_LEFT 0x34U
#define PEARL_AUDIO_TFA_RIGHT 0x35U
#define PEARL_AUDIO_TFA_ID_REG 0x03U
/* The live device reports 0x73 even though the DT compatible string says
 * tfa9874; both revisions are valid TFA98xx speaker amplifiers. */
#define PEARL_AUDIO_TFA9873_REV 0x73U
#define PEARL_AUDIO_TFA9874_REV 0x74U
#define PEARL_AUDIO_RESET_DELAY_US 10000U

/* All clock accesses use full physical addresses and are limited to the
 * IMP_IIC_WRAP_C page by the platform adapter. */
struct pearl_audio_io {
    void *context;
    int (*read32)(void *, lk_u32, lk_u32 *);
    int (*write32)(void *, lk_u32, lk_u32);
    int (*transfer)(void *, unsigned, const unsigned char *, unsigned,
                    unsigned char *, unsigned);
    void (*delay_us)(void *, unsigned);
    /* AFE register writes, speaker stage only. NULL keeps the AFE read-only;
     * the platform adapter limits it to the AFE register window. */
    int (*afe_write32)(void *, lk_u32, lk_u32);
};

struct pearl_audio_report {
    lk_u32 clock_before, clock_after;
    struct lk_gpio_state reset_before, reset_after;
    lk_u32 left_id, right_id;
    unsigned clock_enabled, clock_snapshot_valid, reset_snapshot_valid;
    unsigned attempts, left_valid, right_valid;
    int clock_error, reset_error, left_error, right_error;
    /* Stage 2 read-only prerequisites: PD_AUDIO, AFE gate banks and the
     * I2S3 pinmux. AFE is only read when the power-domain ACK is on. */
    lk_u32 pd_status, afe_gate0, afe_gate1, afe_gate2, afe_i2s3;
    lk_u32 i2s3_mode[PEARL_AUDIO_I2S3_PINS];
    unsigned pd_ack, pd_power_bits, pd_sram_pdn, pd_sram_ack, afe_valid;
    unsigned i2s3_pins_on;
    int prereq_error;
};

/* 0=both TFA98xx identified, 1=bus/clock/gpio usable but an amplifier is
 * missing or has an unexpected revision, -1=clock/GPIO prerequisite failed.
 * The reset line is left deasserted only when at least one amplifier answered;
 * otherwise the inherited GPIO state is restored. */
int pearl_audio_probe(const struct lk_gpio_io *, const struct pearl_audio_io *,
                      struct pearl_audio_report *);
/* Read-only snapshot of the AFE power/clock/pinmux prerequisites. Never
 * enables a clock or a power domain; a failure only sets prereq_error. */
int pearl_audio_prereq(const struct lk_gpio_io *, const struct pearl_audio_io *,
                       struct pearl_audio_report *);
/* Opt-in (audio-probe=1) boot diagnostic; one shot per boot. audio-probe=2
 * also brings the speaker path up (silent until PCM is written to
 * /dev/redwood-audio); audio-probe=3 additionally plays three short test
 * beeps: Left only, Right only, then both. */
void pearl_audio_probe_present(void);

/* ---- Speaker stage --------------------------------------------------------
 * Ported from the working xaga XNU port (Redmi Note 11T Pro: the same MT6895,
 * the same TFA9873 rev 0x0b73 pair on I2C6 0x34/0x35, I2S3 on GPIO21/22/24,
 * GPIO213 reset and GPIO160 speaker switch), commit 17e8bb0 "fix(audio):
 * restore full-scale AFE speaker output". AFE DL1 loops over 16 KiB of AFE
 * SRAM into I2S3: 48 kHz, two 32-bit slots, 16-bit samples in bits 31:16.
 * Samples go out at full scale; the iOS volume already scales the PCM. */
#define PEARL_AUDIO_SPK_SW_PIN 160U
#define PEARL_AUDIO_RATE 48000U
#define PEARL_AUDIO_AFE_SRAM 0x1e102000U
#define PEARL_AUDIO_AFE_SRAM_BYTES 0x4000U
#define PEARL_AUDIO_DL1_FRAMES (PEARL_AUDIO_AFE_SRAM_BYTES / 4U) /* 4096: 16-bit stereo (DL1_HD_MODE=0) */
#define PEARL_AUDIO_AFE_DAC_CON0 0x00000010U
#define PEARL_AUDIO_AFE_DL1_CON0 0x0000004cU
#define PEARL_AUDIO_AFE_DL1_BASE 0x00000054U
#define PEARL_AUDIO_AFE_DL1_CUR 0x0000005cU /* MSB/LSB pairs: base, cur, end */
#define PEARL_AUDIO_AFE_DL1_END 0x00000064U
#define PEARL_AUDIO_AFE_AGENT_ON 0x00001b00U
#define PEARL_AUDIO_AFE_DL1_ON (1U << 4)
#define PEARL_AUDIO_AFE_WINDOW 0x00002000U /* registers below the SRAM */
#define PEARL_AUDIO_TFA_SYS0 0x00U   /* PWDN bit0, AMPE bit3, DCA bit4 */
#define PEARL_AUDIO_TFA_SYS1 0x01U   /* MANSCONF bit2 */
#define PEARL_AUDIO_TFA_FLAGS0 0x10U
#define PEARL_AUDIO_TFA_FLAGS1 0x11U
#define PEARL_AUDIO_TFA_GAIN 0x52U
/* Test beeps: -18 dBFS, loud enough to hear, far below full scale. */
#define PEARL_AUDIO_BEEP_AMPLITUDE 4096U

struct pearl_audio_reg {
    lk_u32 offset, value;
};
/* AFE writes, in order, configuring DL1 -> I2S3; the memif stays off. */
extern const struct pearl_audio_reg pearl_audio_afe_sequence[];
extern const unsigned pearl_audio_afe_sequence_count;
/* TFA9873 rev 0x0b73 vendor init and TDM format (slot registers apart). */
extern const struct pearl_audio_reg pearl_audio_tfa9873_sequence[];
extern const unsigned pearl_audio_tfa9873_sequence_count;

struct pearl_audio_tfa_state {
    lk_u32 id, sys0, sys1, gain, flags0, flags1;
    unsigned writes; /* register writes that succeeded */
    int error;       /* 0, or the negative step that failed */
};

/* One TFA9873 exactly like the xaga port: key2 unlock (0x0f=0x5a6b,
 * 0xa0=0xfb^0x5a, 0xa1=0x5a, 0x0f=0), the vendor sequence, TDM slot (Left
 * 0x34 slot 0, Right 0x35 slot 1), MANSCONF, then PWDN=0 AMPE=1 DCA=1.
 * Refuses any address but 0x34/0x35 and any revision but 0x73. */
int pearl_audio_tfa_init(const struct pearl_audio_io *, unsigned address,
                         struct pearl_audio_tfa_state *);
/* Read-only: id, sys0, sys1, gain and both flag words of one amplifier. */
int pearl_audio_tfa_status(const struct pearl_audio_io *, unsigned address,
                           struct pearl_audio_tfa_state *);
/* Writes pearl_audio_afe_sequence through io->afe_write32. Never starts the
 * memif (PEARL_AUDIO_AFE_AGENT_ON). */
int pearl_audio_afe_setup(const struct pearl_audio_io *);
/* The loop lives in device memory: every helper stores one aligned 32-bit
 * word at a time, never memset/memcpy (DC ZVA faults on device memory). */
void pearl_audio_loop_clear(volatile lk_u32 *slots, unsigned frames);
/* A sine of `cycles` whole periods per loop, so the loop repeats seamlessly
 * (cycles=32 is 750 Hz at 48 kHz with 2048 frames), on the channels in
 * `mask` (bit0 Left, bit1 Right), amplitude 0..32767. */
void pearl_audio_tone_fill(volatile lk_u32 *slots, unsigned frames,
                           unsigned cycles, unsigned amplitude, unsigned mask);
/* Interleaved s16 stereo frames into the loop at *index, wrapping. */
unsigned pearl_audio_loop_put(volatile lk_u32 *slots, unsigned frames,
                              unsigned *index, const short *pcm,
                              unsigned count);
/* /dev/redwood-audio glue (bsd/dev/pearl_audio.c -> xnu_audio.c; that BSD
 * file repeats these two prototypes). The sink takes at most one loop of
 * frames per call and sets *wait_us when the writer is more than 3/4 of a
 * loop ahead of the DMA, so a plain write() is paced in real time. */
int pearl_audio_sink_ready(void);
unsigned pearl_audio_sink_write(const short *pcm, unsigned frames,
                                unsigned *wait_us);
/* Pure pacing rule, host-tested, checked before `frames` more are written:
 * `queued` frames were written since the stream started and the DMA has
 * played `played` of them by now. Returns the microseconds to wait so that
 * the writer stays at most 3/4 of a loop ahead (0: write now). *late is set
 * when the DMA has caught up with everything queued; the caller re-anchors
 * the write position just ahead of the DMA. */
#define PEARL_AUDIO_PACE_HIGH (PEARL_AUDIO_DL1_FRAMES * 3U / 4U)
#define PEARL_AUDIO_PACE_LEAD 256U
unsigned pearl_audio_pace(unsigned long long queued, unsigned frames,
                          unsigned long long played, unsigned *late);
