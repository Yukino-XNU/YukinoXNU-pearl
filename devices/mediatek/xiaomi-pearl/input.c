#include <lk/memu.h>
#include <lk/cpu.h>
#include <lk/log.h>
#include <lk/pearl_options.h>
#include <lk/pmif.h>
#include <lk/probe.h>
#include <platform/mt6895.h>

/* pearl key sources:
 *   volume-down : KPD matrix at 0x1c00e000. LK leaves the matrix pin-muxed;
 *                 the vendor driver writes KP_DEBOUNCE then KP_EN and samples
 *                 KP_MEM1, where the pressed bit reads as 0.
 *   power/up    : MT6363 on SPMI slave 4. The generic PMIF command channel
 *                 (SWINF2, 0x880) is the path that already reports the power
 *                 key on this device; TOPSTATUS bit 1 is power, bit 3 is the
 *                 HOME/volume-up line. Both are active-low.
 */
#define KPD_ENABLE   0x024U    /* KP_EN */
#define KPD_DEBOUNCE 0x018U    /* KP_DEBOUNCE */
#define KPD_STA      0x000U    /* live pressed-key bitmap */
#define KPD_MEM1     0x004U    /* latched bitmap sampled by the vendor driver */

#define PMIC_ID_REG 0x0bU
#define PMIC_KEY_REG 0x1eU
#define PMIC_ID_MT6363 0x63U
#define PMIC_POWER_BIT 0x02U
#define PMIC_HOME_BIT  0x08U

static struct lk_pmif pmif;
static struct lk_pmif settings_pmif;
static struct lk_key_edges edges;
static lk_u64 interval, last_poll;
static lk_u32 supported;
static unsigned char pmic_id;

static int kpd_open(void)
{
    *(volatile __UINT16_TYPE__ *)(lk_uptr)(LK_MT6895_KPD_BASE + KPD_DEBOUNCE) = 20;
    *(volatile __UINT16_TYPE__ *)(lk_uptr)(LK_MT6895_KPD_BASE + KPD_ENABLE) = 1;
    lk_u32 enabled = 0;
    if (lk_probe_read16((const volatile __UINT16_TYPE__ *)(lk_uptr)(LK_MT6895_KPD_BASE + KPD_ENABLE),
                        &enabled) || !(enabled & 1)) return -1;
    return 0;
}

static int kpd_keys(lk_u32 *sta, lk_u32 *mem)
{
    if (!sta || !mem) return -1;
    if (lk_probe_read16((const volatile __UINT16_TYPE__ *)(lk_uptr)(LK_MT6895_KPD_BASE + KPD_STA), sta))
        return -1;
    return lk_probe_read16((const volatile __UINT16_TYPE__ *)(lk_uptr)(LK_MT6895_KPD_BASE + KPD_MEM1), mem);
}

static int pmif_read(void *context, lk_u32 offset, lk_u32 *value)
{
    (void)context;
    if ((offset & 3) || offset > 0x8fb) return -1;
    return lk_probe_read32((const volatile lk_u32 *)(lk_uptr)(LK_MT6895_SPMI_BASE + offset), value);
}

static int pmif_write(void *context, lk_u32 offset, lk_u32 value)
{
    (void)context;
    /* AP SWINF2, shared PMIF layout. Expose no PMIC write-data or reset
     * registers: only the command and command-clear words are writable. */
    if (offset != 0x880 && offset != 0x8a4) return -1;
    if ((offset == 0x880 && (value & (1U << 29))) || (offset == 0x8a4 && value != 1)) return -1;
    return lk_probe_write32((volatile lk_u32 *)(lk_uptr)(LK_MT6895_SPMI_BASE + offset), value);
}

static lk_u64 ticks(void *context) { (void)context; return lk_cpu_ticks(); }

static int pmif_open(struct lk_pmif *bus)
{
    if (!bus) return -1;
    *bus = (struct lk_pmif){0};
    lk_u32 init = 0, issue = 0, frequency = lk_cpu_counter_frequency();
    bus->stage = 10;
    if (frequency < 1000 || frequency > 1000000000 || pmif_read(0, 0, &init)) return -1;
    bus->stage = 11;
    bus->status = init;
    if (pmif_read(0, 0x3b8, &issue)) return -1;
    if (!(init & 1) || !(issue & 1)) { bus->stage = 12; bus->status = issue; return -1; }
    *bus = (struct lk_pmif){.read32 = pmif_read, .write32 = pmif_write, .ticks = ticks,
                           .timeout = frequency / 200, .channel = 0x880};
    return 0;
}

int lk_device_memu_input_init(void)
{
    supported = 0;
    pmic_id = 0;
    lk_u32 frequency = lk_cpu_counter_frequency();
    if (frequency < 1000 || frequency > 1000000000) return -2;
    interval = frequency / 200; /* At most 200 status transactions per second. */
    last_poll = lk_cpu_ticks();
    lk_key_edges_init(&edges, (lk_u64)frequency * 30 / 1000);
    lk_puts("YukinoXNU: initializing pearl keypad / MT6363 keys\n");

    lk_u32 sta = 0, mem = 0;
    if (!kpd_open() && !kpd_keys(&sta, &mem)) {
        supported |= LK_KEY_DOWN;
        lk_puts("YukinoXNU: kpd KP_STA="); lk_puthex(sta);
        lk_puts(" KP_MEM1="); lk_puthex(mem); lk_puts("\n");
    } else {
        lk_puts("YukinoXNU: kpd unavailable\n");
    }

    unsigned char status = 0;
    int pmif_status = pmif_open(&pmif);
    if (!pmif_status) {
        /* A separate bus state keeps an absent RTC spare from poisoning the
         * key poll's PMIF failure flag. */
        settings_pmif = pmif;
        settings_pmif.failed = 0;
        settings_pmif.stage = 0;
        settings_pmif.status = 0;
    }
    if (!pmif_status && !lk_pmif_read8(&pmif, 4, PMIC_ID_REG, &pmic_id) &&
        pmic_id == PMIC_ID_MT6363 && !lk_pmif_read8(&pmif, 4, PMIC_KEY_REG, &status)) {
        supported |= LK_KEY_UP | LK_KEY_POWER;
        lk_puts("YukinoXNU: pmic TOPSTATUS="); lk_puthex(status); lk_puts("\n");
    } else {
        lk_puts("YukinoXNU: pmic keys unavailable id="); lk_puthex(pmic_id);
        lk_puts(" stage="); lk_putdec(pmif.stage);
        lk_puts(" status="); lk_puthex(pmif.status); lk_puts("\n");
    }

    lk_puts("YukinoXNU: menu keys:");
    if (supported & LK_KEY_UP) lk_puts(" volume-up");
    if (supported & LK_KEY_DOWN) lk_puts(" volume-down");
    if (supported & LK_KEY_POWER) lk_puts(" power");
    lk_puts(" (release keys before use)\n");
    return supported ? 0 : -2;
}

enum lk_memu_key lk_device_memu_poll(void)
{
    lk_u64 now = lk_cpu_ticks();
    if (!supported || now - last_poll < interval) return LK_MEMU_NONE;
    last_poll = now;
    lk_u32 pressed = 0, sta = 0, mem = 0;
    int invalid = 0;
    if (supported & LK_KEY_DOWN) {
        if (kpd_keys(&sta, &mem)) { supported &= ~LK_KEY_DOWN; invalid = 1; }
        else if (!(mem & 1)) pressed |= LK_KEY_DOWN;
    }
    unsigned char status = 0;
    if (supported & (LK_KEY_UP | LK_KEY_POWER)) {
        if (lk_pmif_read8(&pmif, 4, PMIC_KEY_REG, &status)) {
            supported &= ~(LK_KEY_UP | LK_KEY_POWER);
            invalid = 1;
        } else {
            if (!(status & PMIC_POWER_BIT)) pressed |= LK_KEY_POWER;
            if (!(status & PMIC_HOME_BIT)) pressed |= LK_KEY_UP;
        }
    }
    /* A failed sample must never become a release/press confirmation edge.
     * Nothing is printed here: the graphical menu owns the framebuffer and a
     * key event must only move the selection, never scroll a log line over
     * the page. The edge is deliberately silent on every output channel. */
    return lk_key_edges_update(&edges, invalid ? ~0U : pressed, now);
}

/* Advanced-menu power off.  The MT6363 TOP_CFG_ELR5 register (0x14b) is the
 * global shutdown used by the stock charger stack.  This is deliberately the
 * only PMIC write in the menu path; a failed transaction leaves the bus
 * marked failed and the caller halts. */
int lk_device_pmic_shutdown(void)
{
    if (!(supported & LK_KEY_POWER)) return -1;
    return lk_pmif_write8(&pmif, 4, 0x14b, 1);
}

/* Advanced-menu persistence.  The MT6685 RTC driver's rtc_spare_reg table maps
 * spare field 2 to RTC base 0x580 + 0x38; the PMIC SPMI slave is 9.  A single
 * byte is enough for the remaining CDC setting and the RTC battery keeps it
 * across a full power cycle.  Unknown bytes leave the built-in default. */
#define PMIC_MT6685_SLAVE       9U
#define PMIC_RTC_SPARE2_REG     0x5b8U
#define PMIC_SETTINGS_MAGIC     0xa0U
#define PMIC_SETTINGS_CDC       0x01U

int lk_device_settings_load(struct lk_boot_options *options)
{
    if (!options || !settings_pmif.read32 || !settings_pmif.write32 ||
        settings_pmif.failed) return -1;
    unsigned char value = 0;
    if (lk_pmif_read8(&settings_pmif, PMIC_MT6685_SLAVE,
                      PMIC_RTC_SPARE2_REG, &value)) return -1;
    if ((value & 0xfcU) != PMIC_SETTINGS_MAGIC) return -2;
    options->cdc = !!(value & PMIC_SETTINGS_CDC);
    return 0;
}

int lk_device_settings_save(const struct lk_boot_options *options)
{
    if (!options || !settings_pmif.read32 || !settings_pmif.write32 ||
        settings_pmif.failed) return -1;
    unsigned char value = PMIC_SETTINGS_MAGIC;
    if (options->cdc) value |= PMIC_SETTINGS_CDC;
    return lk_pmif_write8(&settings_pmif, PMIC_MT6685_SLAVE,
                          PMIC_RTC_SPARE2_REG, value);
}
