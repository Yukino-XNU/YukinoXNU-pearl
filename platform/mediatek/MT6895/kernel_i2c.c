/* MT6895 AP I2C short PIO transfers for the inherited charger/gauge buses.
 *
 * The stock bootloader already initializes i2c5 (MT6375) and i2c7 (BQ28Z610)
 * for the charging animation and power-on battery check.  This adapter keeps
 * the inherited divider, clock source and clock gate, applies only the
 * captured pinmux functions, and serializes short transfers with an IOLock.
 * It deliberately never resets or reprograms a live bus.
 */
#include <lk/xnu_power.h>
#include <IOKit/IOLocks.h>

extern unsigned long ml_io_map(unsigned long, unsigned long);

static struct native_bus {
    lk_uptr registers;
    struct lk_mtk_i2c chip;
    IOLock *lock;
} buses[2];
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
    (void)clock;
    (void)gate;
    if (slot >= 2 || !out || base < 0x11000000 || base > 0x11ffffff ||
        (base & 4095) || scl > 240 || sda > 240 || function > 7)
        return -1;
    struct native_bus *b = &buses[slot];
    if (b->lock)
        return -1;
    b->lock = IOLockAlloc();
    if (!b->lock)
        return -1;
    b->registers = ml_io_map(base, 4096);
    if (!gpio)
        gpio = ml_io_map(0x10005000, 4096);
    if (!b->registers || !gpio)
        return -1;

    /* i2c5: GPIO33/34 function 1; i2c7: GPIO29/30 function 1.  The captured
     * Android pinctrl definitions use the same function number. */
    mode(scl, function);
    mode(sda, function);

    /* The boot chain owns the clock gate and divider.  A zero divider or a
     * reset/busy bit means this inherited bus is not safe to use. */
    lk_u16 divider = read16(b, 0x20);
    lk_u16 control = read16(b, 0x24);
    if (!divider || divider == 0xffff || (control & 1))
        return -1;

    b->chip = (struct lk_mtk_i2c){
        .context = b,
        .read16 = read16,
        .write16 = write16,
        .read8 = read8,
        .write8 = write8,
        .time_us = usec,
    };
    *out = (struct lk_power_bus){.context = b, .transfer = transfer};
    return 0;
}
