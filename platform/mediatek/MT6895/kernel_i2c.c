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
    unsigned clock_gate;
    lk_u64 base;
    unsigned scl, sda, mode;
} buses[3]; /* charger,gauge,and the shared Pearl I2C6 bus. */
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
    if (slot >= 3 || !out || base < 0x11000000 || base > 0x11ffffff ||
        (base & 4095) || scl > 240 || sda > 240 || function > 7)
        return -1;
    /* MT6895 FDT i2c7 main clock is IMPS I2C7, clock ID4/bit4.
     * Registers retaining timing does not establish that its bus clock is
     * enabled. SET/CLR aliases change only this owned gate, never a divider
     * or parent clock. LCD/charger callers with clock=0 keep inheritance. */
    if(clock && (slot!=1 || base!=0x11d04000 || clock!=0x11d07000 || gate!=4))return -1;
    struct native_bus *b = &buses[slot];
    if (b->lock) {
        /* I2C6 carries the LCD bias and both speaker amplifiers. Return the
         * existing bus only for the identical controller and pins so every
         * client shares one IOLock; never alias a different configuration. */
        if (b->base != base || b->clock != clock ||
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
    if(clock){
        b->clock=ml_io_map(clock,4096);b->clock_gate=gate;
        if(!b->clock)return -1;
        volatile lk_u32 *status=(volatile lk_u32 *)(b->clock+0xe00);
        lk_u32 before=*status;
        if(before==0xffffffffU)return -1;
        if(before&(1U<<gate)){
            *(volatile lk_u32 *)(b->clock+0xe04)=1U<<gate;
            __asm__ volatile("dsb sy" ::: "memory");
        }
        printf("YukinoXNU: I2C7 main clock before=%08x after=%08x gate=%u\n",before,*status,gate);
        if(*status&(1U<<gate))return -1;
    }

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
    if(slot==1 && base==0x11d04000){
        /* Captured MT6895 FDT i2c7 SPI151 => GIC INTID183. This bus has
         * no interrupt consumer: keep its GIC entry masked while enabling
         * the controller's completion/error status for software polling. */
        if(yukino_gic_mask_spi(183)){
            printf("YukinoXNU: I2C7 cannot mask owned SPI183; no transactions\n");return -1;
        }
        printf("YukinoXNU: I2C7 SPI183 masked; polling events=000f timeout=100ms\n");
    }

    b->chip = (struct lk_mtk_i2c){
        .context = b,
        .read16 = read16,
        .write16 = write16,
        .read8 = read8,
        .write8 = write8,
        .time_us = usec,
        .poll_mask = slot==1 && base==0x11d04000?0x0fU:0U,
        .timeout_us = slot==1 && base==0x11d04000?100000U:0U,
    };
    b->base = base; b->scl = scl; b->sda = sda; b->mode = function;
    b->clock_gate = clock ? gate : 0;
    *out = (struct lk_power_bus){.context = b, .transfer = transfer};
    return 0;
}
void yukino_i2c_diagnostic(const struct lk_power_bus *bus)
{
    if(!bus)return;
    for(unsigned i=0;i<3;++i)if(bus->context==&buses[i]){
        struct native_bus *b=&buses[i];
        IOLockLock(b->lock);
        printf("YukinoXNU: I2C slot=%u stage=%u status=%04x quarantined=%u start=%04x control=%04x timing=%04x fifo=%04x clock=%08x mask=%04x poll=%04x timeout=%u\n",
            i,b->chip.stage,b->chip.status,b->chip.failed,read16(b,0x24),read16(b,0x10),
            read16(b,0x20),read16(b,0xf4),b->clock?*(volatile lk_u32 *)(b->clock+0xe00):0,
            read16(b,8),b->chip.poll_mask,b->chip.timeout_us);
        IOLockUnlock(b->lock);return;
    }
}
