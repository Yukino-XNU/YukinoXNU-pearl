/* MT6895 AP I2C short PIO transfers for the inherited charger/gauge buses.
 *
 * The stock bootloader already initializes i2c5 (MT6375) and i2c7 (BQ28Z610)
 * for the charging animation and power-on battery check. This adapter keeps
 * the inherited divider and parent clock, enables the documented I2C7 main
 * gate when supplied by the board handoff, and applies the
 * captured pinmux functions, and serializes short transfers with an IOLock.
 * It deliberately never resets or reprograms a live bus.
 */
#include <lk/xnu_power.h>
#include <lk/xnu_irq.h>
#include <IOKit/IOLocks.h>
#include <libkern/libkern.h>

extern unsigned long ml_io_map(unsigned long, unsigned long);

static struct native_bus {
    lk_uptr registers;
    struct lk_mtk_i2c chip;
    IOLock *lock;
    lk_uptr clock;
    lk_u64 clock_phys;
    unsigned clock_gate;
    lk_u64 base;
    unsigned scl, sda, mode;
} buses[4]; /* charger(i2c5), gauge(i2c7), shared i2c6, and haptic i2c1. */
static lk_uptr gpio;

static lk_u64 usec(void *context)
{
    (void)context;
    lk_u64 t, h;
    __asm__ volatile("mrs %0,cntpct_el0" : "=r"(t));
    __asm__ volatile("mrs %0,cntfrq_el0" : "=r"(h));
    return h ? t / h * 1000000 + t % h * 1000000 / h : 0;
}

static lk_u16 read16(void *context, unsigned offset)
{
    return *(volatile lk_u16 *)(((struct native_bus *)context)->registers + offset);
}

static void write16(void *context, unsigned offset, lk_u16 value)
{
    __asm__ volatile("dmb oshst" ::: "memory");
    *(volatile lk_u16 *)(((struct native_bus *)context)->registers + offset) = value;
    __asm__ volatile("dsb osh" ::: "memory");
}

static unsigned char read8(void *context, unsigned offset)
{
    return *(volatile unsigned char *)(((struct native_bus *)context)->registers + offset);
}

static void write8(void *context, unsigned offset, unsigned char value)
{
    __asm__ volatile("dmb oshst" ::: "memory");
    *(volatile unsigned char *)(((struct native_bus *)context)->registers + offset) = value;
    __asm__ volatile("dsb osh" ::: "memory");
}

static void mode(unsigned pin, unsigned function)
{
    volatile lk_u32 *reg = (volatile lk_u32 *)(gpio + 0x300 + (pin / 8) * 16);
    unsigned shift = (pin % 8) * 4;
    lk_u32 old = *reg;
    *reg = (old & ~(15U << shift)) | (function << shift);
    __asm__ volatile("dsb osh" ::: "memory");
}

static int transfer(void *context, unsigned address, const unsigned char *tx,
                    unsigned nt, unsigned char *rx, unsigned nr)
{
    struct native_bus *b = context;
    IOLockLock(b->lock);
    int error = lk_mtk_i2c_transfer(&b->chip, address, tx, nt, rx, nr);
    IOLockUnlock(b->lock);
    return error;
}

int yukino_i2c_open(unsigned slot, lk_u64 base, lk_u64 clock, unsigned gate,
                    unsigned scl, unsigned sda, unsigned function,
                    struct lk_power_bus *out)
{
    if (slot >= 4 || !out || base < 0x11000000 || base > 0x11ffffff ||
        (base & 4095) || scl > 240 || sda > 240 || function > 7)
        return -1;
    /* MT6895 FDT i2c7 main clock is IMPS I2C7 (clock ID4/bit4) and i2c1 main
     * clock is IMPS I2C1 (clock ID0/bit0). SET/CLR aliases change only the
     * owned gate, never a divider or parent clock. */
    if (clock) {
        int ok_i2c7 = (slot == 1 && base == 0x11d04000 && clock == 0x11d07000 && gate == 4);
        int ok_i2c1 = (slot == 3 && base == 0x11d00000 && clock == 0x11d07000 && gate == 0);
        if (!ok_i2c7 && !ok_i2c1)
            return -1;
    }
    struct native_bus *b = &buses[slot];
    if (b->lock) {
        /* I2C6 carries the LCD bias and both speaker amplifiers. Return the
         * existing bus only for the identical controller and pins so every
         * client shares one IOLock; never alias a different configuration. */
        if (b->base != base || b->clock_phys != clock ||
            (clock && b->clock_gate != gate) || b->scl != scl ||
            b->sda != sda || b->mode != function)
            return -1;
        *out = (struct lk_power_bus){.context = b, .transfer = transfer};
        return 0;
    }
    b->lock = IOLockAlloc();
    if (!b->lock)
        return -1;
    b->registers = ml_io_map(base, 4096);
    if (!gpio)
        gpio = ml_io_map(0x10005000, 4096);
    if (!b->registers || !gpio)
        return -1;
    if (clock) {
        b->clock = ml_io_map(clock, 4096);
        b->clock_phys = clock;
        b->clock_gate = gate;
        if (!b->clock)
            return -1;
        volatile lk_u32 *status = (volatile lk_u32 *)(b->clock + 0xe00);
        lk_u32 before = *status;
        if (before == 0xffffffffU)
            return -1;
        if (before & (1U << gate)) {
            *(volatile lk_u32 *)(b->clock + 0xe04) = 1U << gate;
            __asm__ volatile("dsb sy" ::: "memory");
        }
        printf("YukinoXNU: I2C slot=%u main clock before=%08x after=%08x gate=%u\n",
               slot, before, *status, gate);
        if (*status & (1U << gate))
            return -1;
    }

    /* i2c5: GPIO33/34 function 1; i2c7: GPIO29/30 function 1; i2c1: GPIO8/9 function 1. */
    mode(scl, function);
    mode(sda, function);

    /* The boot chain owns the clock gate and divider. For i2c1 (haptic), if
     * the bootloader left TIMING at 0, inherit the full proven MT6895 IMPS
     * 400kHz controller configuration from i2c7 (same 0x11d07000 clock domain)
     * or conservative 400kHz defaults. */
    lk_u16 divider = read16(b, 0x20);
    lk_u16 control = read16(b, 0x24);
    if (slot == 3 && base == 0x11d00000 && !divider) {
        int have_ref = (buses[1].registers != 0 && read16(&buses[1], 0x20) != 0);
        lk_u16 ref_timing  = have_ref ? read16(&buses[1], 0x20) : 0x0206U;
        lk_u16 ref_io_cfg  = have_ref ? read16(&buses[1], 0x34) : 0x0003U;
        lk_u16 ref_clkdiv  = have_ref ? read16(&buses[1], 0x4c) : 0x0000U;
        lk_u16 ref_dcm     = have_ref ? read16(&buses[1], 0x50) : 0x0000U;
        lk_u16 ref_ltiming = have_ref ? read16(&buses[1], 0x54) : 0x0206U;
        lk_u16 ref_extconf = have_ref ? read16(&buses[1], 0x58) : 0x1801U;
        write16(b, 0x34, ref_io_cfg);
        write16(b, 0x4c, ref_clkdiv);
        write16(b, 0x50, ref_dcm);
        write16(b, 0x54, ref_ltiming);
        write16(b, 0x58, ref_extconf);
        write16(b, 0x20, ref_timing);
        divider = read16(b, 0x20);
        printf("YukinoXNU: I2C1 seeded timing=%04x ltiming=%04x clkdiv=%04x io=%04x ext=%04x (ref=%d)\n",
               divider, ref_ltiming, ref_clkdiv, ref_io_cfg, ref_extconf, have_ref);
    }
    if (!divider || divider == 0xffff || (control & 1))
        return -1;
    if (slot == 1 && base == 0x11d04000) {
        /* Captured MT6895 FDT i2c7 SPI151 => GIC INTID183. This bus has
         * no interrupt consumer: keep its GIC entry masked while enabling
         * the controller's completion/error status for software polling. */
        if (yukino_gic_mask_spi(183)) {
            printf("YukinoXNU: I2C7 cannot mask owned SPI183; no transactions\n");
            return -1;
        }
        printf("YukinoXNU: I2C7 SPI183 masked; polling events=000f timeout=100ms\n");
    } else if (slot == 3 && base == 0x11d00000) {
        /* Captured MT6895 FDT i2c1 SPI145 (0x91) => GIC INTID177. */
        if (yukino_gic_mask_spi(177)) {
            printf("YukinoXNU: I2C1 cannot mask owned SPI177; no transactions\n");
            return -1;
        }
        printf("YukinoXNU: I2C1 SPI177 masked; polling events=000f timeout=100ms\n");
    }

    int polled_imps = (slot == 1 && base == 0x11d04000) || (slot == 3 && base == 0x11d00000);
    b->chip = (struct lk_mtk_i2c){
        .context = b,
        .read16 = read16,
        .write16 = write16,
        .read8 = read8,
        .write8 = write8,
        .time_us = usec,
        .poll_mask = polled_imps ? 0x0fU : 0U,
        .timeout_us = polled_imps ? 100000U : 0U,
    };
    b->base = base; b->scl = scl; b->sda = sda; b->mode = function;
    b->clock_gate = clock ? gate : 0;
    *out = (struct lk_power_bus){.context = b, .transfer = transfer};
    return 0;
}
void yukino_i2c_diagnostic(const struct lk_power_bus *bus)
{
    if(!bus)return;
    for(unsigned i=0;i<4;++i)if(bus->context==&buses[i]){
        struct native_bus *b=&buses[i];
        IOLockLock(b->lock);
        printf("YukinoXNU: I2C slot=%u stage=%u status=%04x quarantined=%u start=%04x control=%04x timing=%04x fifo=%04x clock=%08x mask=%04x poll=%04x timeout=%u\n",
            i,b->chip.stage,b->chip.status,b->chip.failed,read16(b,0x24),read16(b,0x10),
            read16(b,0x20),read16(b,0xf4),b->clock?*(volatile lk_u32 *)(b->clock+0xe00):0,
            read16(b,8),b->chip.poll_mask,b->chip.timeout_us);
        IOLockUnlock(b->lock);return;
    }
}
