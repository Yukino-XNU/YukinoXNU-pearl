#include <lk/adt.h>
#include <lk/xnu.h>
#include <lk/xnu_power.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef const char *DTEntry;
#define kSuccess 0
static unsigned char adt[LK_ADT_MAX_SIZE];static unsigned adt_bytes;
static unsigned bus_opens,diagnostics,gauge_fail=1,charger_fail;
static unsigned hw_gauge[256];
static unsigned char hw_charger[256];
static int SecureDTGetProperty(DTEntry node,const char *key,const void **v,unsigned *n)
{return lk_adt_lookup(adt,adt_bytes,node,key,v,n);}
static int SecureDTLookupEntry(DTEntry parent,const char *path,DTEntry *node)
{assert(!parent);const void *v;unsigned n;int rc=lk_adt_lookup(adt,adt_bytes,path,"compatible",&v,&n);if(!rc)*node=path;return rc;}
static int transfer(void *unused,unsigned address,const unsigned char *tx,unsigned nt,unsigned char *rx,unsigned nr)
{
    (void)unused;assert(nt==1&&tx&&rx&&nr); /* all charge/gauge accesses read-only */
    if(address==0x55){assert(nr==2);if(gauge_fail){--gauge_fail;return -1;}unsigned n=hw_gauge[*tx];rx[0]=n;rx[1]=n>>8;return 0;}
    assert(address==0x34&&nr==1);if(charger_fail)return -1;*rx=hw_charger[*tx];return 0;
}
int yukino_i2c_open(unsigned slot,lk_u64 base,lk_u64 clock,unsigned gate,unsigned scl,unsigned sda,unsigned mode,struct lk_power_bus *out)
{
    assert(mode==1);
    if(slot==0)assert(base==0x11280000&&!clock&&!gate&&scl==33&&sda==34);
    else assert(slot==1&&base==0x11d04000&&clock==0x11d07000&&gate==4&&scl==29&&sda==30);
    ++bus_opens;*out=(struct lk_power_bus){0,transfer};return 0;
}
void yukino_i2c_diagnostic(const struct lk_power_bus *b){assert(b);++diagnostics;}
#include "../../devices/mediatek/xiaomi-pearl/xnu_power.c"
int lk_device_xnu_power(struct lk_adt_writer *,const struct lk_xnu_environment *);
static int irq_binding(const struct lk_fdt_event *e,void *arg)
{
    unsigned *state=arg;
    if(e->type==LK_FDT_NODE_BEGIN&&e->depth==2)state[0]=!strcmp(e->name,"i2c@11d04000");
    if(e->type==LK_FDT_PROPERTY&&e->depth==2&&state[0]&&!strcmp(e->name,"interrupts")){
        const unsigned char expected[]={0,0,0,0,0,0,0,151,0,0,0,4,0,0,0,0};
        assert(e->size==sizeof(expected)&&!memcmp(e->value,expected,sizeof(expected)));state[1]=1;
    }
    return 0;
}
int main(int argc,char **argv)
{
    assert(argc==2);FILE *f=fopen(argv[1],"rb");assert(f&&!fseek(f,0,SEEK_END));long size=ftell(f);assert(size>0);rewind(f);
    unsigned char *raw=malloc(size);assert(raw&&fread(raw,1,size,f)==(unsigned long)size);fclose(f);
    struct lk_fdt tree;assert(!lk_fdt_open(raw,size,&tree));
    unsigned irq[2]={0};assert(!lk_fdt_visit(&tree,irq_binding,irq)&&irq[1]);
    struct lk_xnu_environment env={.tree=&tree};struct lk_adt_writer w;
    assert(!lk_adt_init(&w,adt,sizeof(adt))&&!lk_adt_begin(&w,"device-tree")&&!lk_device_xnu_power(&w,&env));
    assert(!lk_adt_end(&w)&&!lk_adt_finish(&w,&adt_bytes));
    const void *wdt_value;unsigned wdt_bytes;lk_u64 wdt_range[2];
    assert(!lk_adt_lookup(adt,adt_bytes,"/yukino-power","watchdog-registers",&wdt_value,&wdt_bytes));
    assert(wdt_bytes==sizeof(wdt_range));memcpy(wdt_range,wdt_value,wdt_bytes);
    assert(wdt_range[0]==0x1c007000&&wdt_range[1]==0x100);
    /* Actual captured gauge reference:100%,4.338V,22.7C,492 cycles. */
    hw_gauge[0x2c]=100;hw_gauge[6]=2957;hw_gauge[8]=4338;hw_gauge[0xa]=32;
    hw_gauge[0x10]=4622;hw_gauge[0x12]=4624;hw_gauge[0x3c]=5080;hw_gauge[0x2a]=492;
    hw_charger[0]=0x72;hw_charger[0xe0]=1;hw_charger[0x20]=1;hw_charger[0x34]=7;
    hw_charger[0x22]=38;hw_charger[0x26]=30;
    assert(yukino_power_open()!=0&&bus_opens==2&&diagnostics==1);
    assert(!yukino_power_open()&&bus_opens==2); /* reuse buses after first NACK */
    struct lk_battery_sample sample;
    assert(!yukino_power_sample(&sample)&&sample.soc==100&&sample.full&&sample.external&&!sample.charging);
    assert(sample.voltage_mv==4338&&sample.temperature_decic==227&&sample.input_limit_ma==1000);
    hw_charger[0x34]=4;assert(!yukino_power_sample(&sample)&&sample.charging);
    hw_charger[0xe0]=0;assert(!yukino_power_sample(&sample)&&!sample.external&&!sample.charging);
    charger_fail=1;assert(!yukino_power_sample(&sample)&&sample.soc==100&&!sample.external&&!sample.charging);
    free(raw);puts("PASS: actual boot FDT -> LK power ADT -> native board adapter and real gauge/charger protocols; startup NACK retry reuses buses; no charge-control writes");
}
