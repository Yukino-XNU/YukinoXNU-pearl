#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <lk/xnu_power.h>
typedef struct {unsigned locked;} IOLock;
static IOLock locks[4];static unsigned allocations,transfers,hold_clock;
static unsigned spi_masks,fail_spi;
int yukino_gic_mask_spi(unsigned irq){assert(irq==183);++spi_masks;return fail_spi?-1:0;}
static uint32_t gauge_regs[1024],charger_regs[1024],lcd_regs[1024],gpio_regs[1024],clock_regs[1024];
IOLock *IOLockAlloc(void){assert(allocations<4);return &locks[allocations++];}
void IOLockLock(IOLock *l){assert(!l->locked);l->locked=1;}
void IOLockUnlock(IOLock *l){assert(l->locked);l->locked=0;}
unsigned long ml_io_map(unsigned long a,unsigned long n){
    assert(n==4096);
    switch(a){case 0x11d04000:return (uintptr_t)gauge_regs;case 0x11280000:return (uintptr_t)charger_regs;
    case 0x11281000:return (uintptr_t)lcd_regs;case 0x10005000:return (uintptr_t)gpio_regs;case 0x11d07000:return (uintptr_t)clock_regs;default:abort();}
}
static void model_barrier(void){
    assert(!(clock_regs[0xe04/4]&~16U));
    if(!hold_clock)clock_regs[0xe00/4]&=~clock_regs[0xe04/4];clock_regs[0xe04/4]=0;
}
int lk_mtk_i2c_transfer(struct lk_mtk_i2c *b,unsigned a,const unsigned char *t,unsigned nt,unsigned char *r,unsigned nr){
    assert(b&&a==0x55&&nt==1&&nr==2&&t&&r);assert(!(clock_regs[0xe00/4]&16));
    assert(spi_masks==1&&b->poll_mask==0x0f&&b->timeout_us==100000);++transfers;r[0]=99;r[1]=0;return 0;
}
#include "native_i2c_under_test.h"
static void reset_model(void){
    memset(buses,0,sizeof(buses));gpio=0;allocations=transfers=hold_clock=0;memset(locks,0,sizeof(locks));
    spi_masks=fail_spi=0;
    memset(gpio_regs,0xa5,sizeof(gpio_regs));memset(clock_regs,0,sizeof(clock_regs));
    memset(gauge_regs,0,sizeof(gauge_regs));memset(lcd_regs,0,sizeof(lcd_regs));
    gauge_regs[0x20/4]=lcd_regs[0x20/4]=123;clock_regs[0xe00/4]=0xb0;
}
int main(void){
    struct lk_power_bus bus,lcd;
    reset_model();assert(!yukino_i2c_open(1,0x11d04000,0x11d07000,4,29,30,1,&bus));
    assert(clock_regs[0xe00/4]==0xa0&&gauge_regs[0x20/4]==123);
    assert((gpio_regs[0x330/4]&0x0ff00000U)==0x01100000U);
    assert(!yukino_i2c_open(2,0x11281000,0,0,31,32,1,&lcd));
    assert(clock_regs[0xe00/4]==0xa0&&buses[2].clock==0&&lcd_regs[0x20/4]==123&&!buses[2].chip.poll_mask&&!buses[2].chip.timeout_us);
    /* The speaker probe shares the already-open I2C6 bus and its lock. */
    struct lk_power_bus lcd2;
    assert(!yukino_i2c_open(2,0x11281000,0,0,31,32,1,&lcd2)&&lcd2.context==lcd.context);
    assert(yukino_i2c_open(2,0x11281000,0,0,31,33,1,&lcd2));
    assert(yukino_i2c_open(2,0x11d04000,0,0,31,32,1,&lcd2));
    assert(clock_regs[0xe00/4]==0xa0);
    unsigned char t=0x2c,r[2];assert(!bus.transfer(bus.context,0x55,&t,1,r,2)&&transfers==1&&r[0]==99);
    yukino_i2c_diagnostic(&bus);
    reset_model();hold_clock=1;assert(yukino_i2c_open(1,0x11d04000,0x11d07000,4,29,30,1,&bus)&&!transfers);
    reset_model();assert(yukino_i2c_open(1,0x11d04000,0x11d07000,3,29,30,1,&bus)&&!allocations);
    reset_model();gauge_regs[0x24/4]=1;assert(yukino_i2c_open(1,0x11d04000,0x11d07000,4,29,30,1,&bus)&&!transfers);
    reset_model();gauge_regs[0x20/4]=0;assert(yukino_i2c_open(1,0x11d04000,0x11d07000,4,29,30,1,&bus)&&!transfers);
    reset_model();fail_spi=1;assert(yukino_i2c_open(1,0x11d04000,0x11d07000,4,29,30,1,&bus)&&!transfers&&spi_masks==1);
    puts("PASS: actual native I2C7 clock bit4 isolation/readback, inherited LCD timing/clock, pins, bus lock, rejected foreign gate and busy/untimed bus");
}
