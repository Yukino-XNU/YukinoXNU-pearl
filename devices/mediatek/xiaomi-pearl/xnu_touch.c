/* Pearl Novatek NT36672E SPI touch adapter.
 *
 * The controller sits on inherited SPI2 at 0x11012000 with the MT6895
 * SPI2_A pin group (GPIO109..112) and INT on GPIO135.  The protocol is the
 * normal Novatek SPI page/event-buffer protocol:
 *
 *   0xff, page[22:15], page[14:7]       set page
 *   command | 0x80, data...             write at the low seven bits
 *   command & 0x7f, dummy...            read; data starts after two RX bytes
 *
 * No firmware is downloaded or modified here.  The stock bootloader/panel
 * bring-up has already loaded the controller firmware; if the event page
 * does not answer, the adapter performs the standard bootloader reset once
 * and waits for the controller's reset-complete state.
 */
#include <lk/xnu_touch.h>
#include <lk/xnu_power.h>
#include <lk/spi.h>
#include <libkern/libkern.h>
#include <pexpert/device_tree.h>
#include <kern/debug.h>

extern unsigned long ml_io_map(unsigned long, unsigned long);

#define NVT_EVENT_BUF_A      0x21c00U
#define NVT_EVENT_BUF_B      0x22d00U
#define NVT_EVENT_FWINFO     0x78U
#define NVT_EVENT_RESET      0x60U
#define NVT_ENG_RESET_ADDR   0x7fff80U
#define NVT_SW_RESET_ADDR    0x3f0feU
#define NVT_RD_FAST_ADDR     0x3f310U
/* One FIFO-sized read is enough for five contacts and avoids deasserting CS
 * in the middle of a Novatek reply. */
#define NVT_REPORT_LEN       31U
#define NVT_REPORT_POINTS    ((NVT_REPORT_LEN - 1U) / 6U)

static struct {
    lk_uptr spi;
    lk_uptr gpio;
    lk_uptr perao;
    lk_uptr mux;
    lk_u32 pins[5];
    lk_u32 bounds[2];
    lk_u32 event_base;
    lk_u16 max_x;
    lk_u16 max_y;
    struct lk_spi controller;
    void (*delay_ms)(unsigned);
    unsigned char last_report[8];
    unsigned stage;
    unsigned packets;
    unsigned errors;
    unsigned ready;
} touch;

static struct lk_touch_diagnostics diagnostic;

static void touch_log(void)
{
    struct lk_touch_diagnostics d;
    char a[112], b[112];
    yukino_touch_diagnostics(&d);
    snprintf(a, sizeof(a),
             "TOUCH ready=%d st=%d poll=%u rx=%u ok=%u err=%u",
             d.ready, d.status, d.polls, d.packets, d.frames, d.rejected);
    snprintf(b, sizeof(b),
             "SPI2 f=%02x p=%02x xy=%u,%u req=%u irq=%u",
             d.flags, d.point, d.x, d.y, d.request, d.irq);
    /* Same corot HUD sink used by POWER/WIFI.  Do not use the synthetic
     * touchText path: corot's proven path is yukino_ui_power() -> powerText. */
    yukino_ui_power(a, b);
}

static lk_u32 rd(lk_uptr base, lk_u32 offset)
{
    return *(volatile lk_u32 *)(base + offset);
}

static void wr(lk_uptr base, lk_u32 offset, lk_u32 value)
{
    __asm__ volatile("dmb oshst" ::: "memory");
    *(volatile lk_u32 *)(base + offset) = value;
    __asm__ volatile("dsb osh" ::: "memory");
}

static void bits(lk_uptr base, lk_u32 offset, lk_u32 mask, lk_u32 value)
{
    wr(base, offset, (rd(base, offset) & ~mask) | (value & mask));
}

static void mode(unsigned pin, unsigned function)
{
    unsigned shift = (pin % 8) * 4;
    bits(touch.gpio, 0x300 + (pin / 8) * 16, 15U << shift, function << shift);
}

static lk_u64 time_us(void *context)
{
    (void)context;
    lk_u64 t, h;
    __asm__ volatile("mrs %0,cntpct_el0" : "=r"(t));
    __asm__ volatile("mrs %0,cntfrq_el0" : "=r"(h));
    return h ? t / h * 1000000 + t % h * 1000000 / h : 0;
}

static lk_u32 spi_read(void *context, lk_u32 offset)
{
    (void)context;
    return rd(touch.spi, offset);
}

static void spi_write(void *context, lk_u32 offset, lk_u32 value)
{
    (void)context;
    wr(touch.spi, offset, value);
}

static int transfer(void *context, const unsigned char *tx, unsigned char *rx,
                    lk_u32 size)
{
    (void)context;
    return lk_mtk_spi_transfer(&touch.controller, tx, rx, size);
}

static int map_reg(DTEntry node, const char *name, lk_uptr *out)
{
    const void *property;
    unsigned length;
    lk_u64 pair[2];
    if (SecureDTGetProperty(node, name, &property, &length) != kSuccess ||
        length != sizeof(pair))
        return -1;
    memcpy(pair, property, sizeof(pair));
    if (pair[0] < 0x10000000 || pair[0] > 0x1fffffff ||
        pair[1] < 0x100 || pair[1] > 0x1000 || (pair[0] & 0xfff))
        return -1;
    *out = ml_io_map(pair[0], pair[1]);
    return *out ? 0 : -1;
}

static int property(DTEntry node, const char *name, void *out, unsigned size)
{
    const void *property;
    unsigned length;
    if (SecureDTGetProperty(node, name, &property, &length) != kSuccess ||
        length != size)
        return -1;
    memcpy(out, property, size);
    return 0;
}

static int nvt_write(const unsigned char *data, unsigned length)
{
    unsigned char tx[96] = {0}, rx[96];
    if (!data || !length || length > 90)
        return -1;
    memcpy(tx, data, length);
    tx[0] |= 0x80;
    return transfer(NULL, tx, rx, length);
}

/* Read `length` bytes after the command.  The controller returns two leading
 * bytes before the payload; the Novatek Linux driver discards rbuf[0..1]. */
static int nvt_read(unsigned char command, unsigned char *data, unsigned length)
{
    unsigned char tx[96] = {0}, rx[96];
    if (!data || length < 2 || length > 90)
        return -1;
    tx[0] = command & 0x7f;
    if (transfer(NULL, tx, rx, length + 1))
        return -1;
    for (unsigned i = 1; i < length; ++i)
        data[i] = rx[i + 1];
    data[0] = command;
    return 0;
}

static int nvt_set_page(lk_u32 address)
{
    unsigned char page[3] = {
        0xff,
        (unsigned char)((address >> 15) & 0xff),
        (unsigned char)((address >> 7) & 0xff),
    };
    return nvt_write(page, sizeof(page));
}

static int nvt_read_addr(lk_u32 address, unsigned char *data, unsigned length)
{
    if (nvt_set_page(address))
        return -1;
    return nvt_read((unsigned char)(address & 0x7f), data, length);
}

static int nvt_write_addr(lk_u32 address, unsigned char value)
{
    unsigned char data[2] = {(unsigned char)(address & 0x7f), value};
    if (nvt_set_page(address))
        return -1;
    return nvt_write(data, sizeof(data));
}

static int nvt_wait_reset(void)
{
    unsigned char status[8];
    for (unsigned i = 0; i < 50; ++i) {
        if (!nvt_read_addr(touch.event_base | NVT_EVENT_RESET, status,
                           sizeof(status)) &&
            status[1] >= 0xa0 && status[1] <= 0xaf)
            return 0;
        if (touch.delay_ms)
            touch.delay_ms(10);
        else
            for (volatile unsigned n = 0; n < 100000; ++n)
                ;
    }
    return -1;
}

static int nvt_eng_reset(void)
{
    if (nvt_write_addr(NVT_ENG_RESET_ADDR, 0x5a))
        return -1;
    if (touch.delay_ms)
        touch.delay_ms(1);
    return 0;
}

static int nvt_bootloader_reset(void)
{
    if (nvt_write_addr(NVT_SW_RESET_ADDR, 0x69))
        return -1;
    if (touch.delay_ms)
        touch.delay_ms(5);
    /* Disable the fast-read path before the controller reboots its firmware. */
    return nvt_write_addr(NVT_RD_FAST_ADDR, 0x00);
}

static int nvt_parse_bounds(const unsigned char *info, unsigned length)
{
    if (!info || length < 17 || (info[1] + info[2]) != 0xff)
        return -1;
    unsigned x = ((unsigned)info[5] << 8) | info[6];
    unsigned y = ((unsigned)info[7] << 8) | info[8];
    if (x < 100 || y < 100 || x > 0xffff || y > 0xffff)
        return -1;
    touch.max_x = (lk_u16)x;
    touch.max_y = (lk_u16)y;
    return 0;
}

static int nvt_read_info(unsigned char *info)
{
    if (!info ||
        nvt_read_addr(touch.event_base | NVT_EVENT_FWINFO, info, 17))
        return -1;
    return nvt_parse_bounds(info, 17);
}

static int nvt_select_event_page(unsigned char *info)
{
    touch.event_base = NVT_EVENT_BUF_A;
    if (!nvt_read_info(info))
        return 0;
    touch.event_base = NVT_EVENT_BUF_B;
    if (!nvt_read_info(info))
        return 0;
    return -1;
}

static int nvt_open(void)
{
    unsigned char info[24] = {0};
    int valid = 0;

    /* Match the stock NT36xxx probe: engineering reset first, then the
     * bootloader reset.  Some panels leave the controller in its boot ROM
     * after the bootloader handoff, where the event page does not exist until
     * this sequence runs. */
    touch.stage = 5;
    (void)nvt_eng_reset();
    if (nvt_bootloader_reset()) {
        printf("YukinoXNU: NVT bootloader reset failed\n");
    } else {
        if (touch.delay_ms)
            touch.delay_ms(10);
        touch.event_base = NVT_EVENT_BUF_A;
        (void)nvt_wait_reset();
    }

    if (!nvt_select_event_page(info))
        valid = 1;
    if (!valid) {
        touch.stage = 6;
        printf("YukinoXNU: NVT firmware info invalid; retrying reset\n");
        (void)nvt_eng_reset();
        (void)nvt_bootloader_reset();
        if (touch.delay_ms)
            touch.delay_ms(10);
        if (touch.event_base)
            (void)nvt_wait_reset();
        if (!nvt_select_event_page(info))
            valid = 1;
    }
    if (!valid) {
        /* Keep the panel usable even when a generated firmware image does not
         * expose the old NT36672A info page.  The report parser is still
         * bounded by the panel's physical geometry. */
        touch.max_x = (lk_u16)touch.bounds[0];
        touch.max_y = (lk_u16)touch.bounds[1];
        touch.stage = 7;
        printf("YukinoXNU: NVT info unavailable; using panel bounds %ux%u\n",
               touch.max_x, touch.max_y);
    } else {
        printf("YukinoXNU: NVT touch fw=%u page=0x%x info=%02x %02x %02x %02x %02x %02x %02x %02x\n",
               info[1], touch.event_base, info[1], info[2], info[3], info[4],
               info[5], info[6], info[7], info[8]);
    }
    if (!touch.max_x || !touch.max_y || touch.max_x > 0xffff ||
        touch.max_y > 0xffff)
        return -1;
    if (nvt_set_page(touch.event_base))
        return -1;
    return 0;
}

static int nvt_poll(struct lk_touch_frame *out)
{
    unsigned char report[NVT_REPORT_LEN + 1] = {0};
    if (!out || !touch.ready)
        return 0;
    if (nvt_read_addr(touch.event_base, report, NVT_REPORT_LEN)) {
        ++touch.errors;
        return touch.controller.failed ? -3 : -1;
    }
    memcpy(touch.last_report, report + 1, sizeof(touch.last_report));
    ++touch.packets;

    struct lk_touch_frame frame = {0};
    for (unsigned i = 0; i < NVT_REPORT_POINTS; ++i) {
        const unsigned char *point = report + 1 + i * 6;
        unsigned id = point[0] >> 3;
        unsigned state = point[0] & 0x07;
        if (id < 1 || id > LK_TOUCH_CONTACTS ||
            (state != 1 && state != 2))
            continue;
        unsigned x = ((unsigned)point[1] << 4) | (point[3] >> 4);
        unsigned y = ((unsigned)point[2] << 4) | (point[3] & 0x0f);
        if (!touch.max_x || !touch.max_y || x >= touch.max_x ||
            y >= touch.max_y)
            continue;
        frame.mask |= 1U << (id - 1);
        frame.x[id - 1] = (lk_u16)x;
        frame.y[id - 1] = (lk_u16)y;
    }
    *out = frame;
    return 1;
}

int yukino_touch_open(void (*delay_ms)(unsigned))
{
    DTEntry node;
    const void *kind;
    unsigned length;
    if (!delay_ms || SecureDTLookupEntry(NULL, "/yukino-touch", &node) != kSuccess)
        return 0;
    if (SecureDTGetProperty(node, "compatible", &kind, &length) != kSuccess ||
        length != sizeof("mediatek,mt6895-novatek-spi") ||
        memcmp(kind, "mediatek,mt6895-novatek-spi", length))
        return 0;

    touch.delay_ms = delay_ms;
    touch.stage = 1;
    if (map_reg(node, "reg", &touch.spi) ||
        map_reg(node, "gpio-reg", &touch.gpio) ||
        map_reg(node, "clock-reg", &touch.perao) ||
        map_reg(node, "mux-reg", &touch.mux) ||
        property(node, "pins", touch.pins, sizeof(touch.pins)) ||
        property(node, "raw-bounds", touch.bounds, sizeof(touch.bounds)))
        goto failed;

    if (touch.pins[0] != 109 || touch.pins[1] != 110 ||
        touch.pins[2] != 111 || touch.pins[3] != 112 ||
        touch.pins[4] != 135 || !touch.bounds[0] || !touch.bounds[1] ||
        touch.bounds[0] > 0xffff || touch.bounds[1] > 0xffff)
        goto failed;

    /* SPI_SEL: tck_26m parent; perao0 SPI2 gate bit 19 is active-low. */
    bits(touch.mux, 0x80, 0x70000, 0);
    wr(touch.perao, 0x3c, rd(touch.perao, 0x3c) & ~(1U << 19));

    for (unsigned i = 0; i < 4; ++i)
        mode(touch.pins[i], 1);
    mode(touch.pins[4], 0);

    touch.controller = (struct lk_spi){
        .context = NULL,
        .read = spi_read,
        .write = spi_write,
        .time_us = time_us,
        .source_hz = 26000000,
        .speed_hz = 6000000,
        .timeout_us = 5000,
        .pad = 0,
    };
    if (lk_mtk_spi_init(&touch.controller))
        goto failed;

    touch.stage = 2;
    if (nvt_open())
        goto failed;
    touch.ready = 1;
    printf("YukinoXNU: Novatek NT36672E touch ready SPI2 %ux%u\n",
           touch.max_x, touch.max_y);
    touch_log();
    return 1;

failed:
    printf("YukinoXNU: touch unavailable stage=%u SPI2=0x%x\n",
           touch.stage, touch.stage >= 2 ? rd(touch.spi, 0x20) : 0);
    touch_log();
    return -1;
}

int yukino_touch_poll(struct lk_touch_frame *frame)
{
    if (!frame || !touch.ready)
        return 0;
    int status = nvt_poll(frame);
    if (status == 1) {
        if (frame->mask)
            __atomic_add_fetch(&diagnostic.frames, 1, __ATOMIC_RELAXED);
        diagnostic.flags = touch.last_report[0];
        diagnostic.point = touch.last_report[0];
        diagnostic.x = (lk_u32)touch.last_report[1] << 4 |
                       (touch.last_report[3] >> 4);
        diagnostic.y = (lk_u32)touch.last_report[2] << 4 |
                       (touch.last_report[3] & 0xf);
    } else if (status < 0) {
        __atomic_add_fetch(&diagnostic.rejected, 1, __ATOMIC_RELAXED);
    }
    __atomic_add_fetch(&diagnostic.polls, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&diagnostic.packets, touch.packets, __ATOMIC_RELAXED);
    static unsigned log_divider;
    if ((++log_divider & 31U) == 0)
        touch_log();
    return status;
}

void yukino_touch_bounds(lk_u32 *x, lk_u32 *y)
{
    if (x)
        *x = touch.max_x ? touch.max_x : touch.bounds[0];
    if (y)
        *y = touch.max_y ? touch.max_y : touch.bounds[1];
}

void yukino_touch_diagnostics(struct lk_touch_diagnostics *out)
{
    if (!out)
        return;
    *out = diagnostic;
    out->ready = touch.ready ? 1 : -1;
    out->status = touch.ready ? 0 : -(int)touch.stage;
    out->irq = 0;
    out->page = touch.event_base;
    for (unsigned i = 0; i < 8; ++i)
        out->raw[i] = touch.last_report[i];
}


