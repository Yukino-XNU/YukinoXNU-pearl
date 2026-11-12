/* Register protocol from Xiaomi corot-t-oss bq28z610.c/.h.
 * Reads only: no unseal keys, calibration, flash or authentication commands.
 */
#include <lk/power.h>
static int word(const struct lk_power_bus *b,unsigned address,unsigned reg,unsigned *out)
{
    unsigned char command=(unsigned char)reg,data[2];
    if(b->transfer(b->context,address,&command,1,data,2))return -1;
    *out=data[0]|((unsigned)data[1]<<8);return 0;
}
int lk_bq28z610_sample(const struct lk_power_bus *b,unsigned address,struct lk_battery_sample *out)
{return lk_bq28z610_sample_status(b,address,out,0);}
int lk_bq28z610_sample_status(const struct lk_power_bus *b,unsigned address,
    struct lk_battery_sample *out,struct lk_gauge_status *status)
{
    struct lk_gauge_status local={0,0xff,0};if(!status)status=&local;*status=local;
    if(!b || !b->transfer || !out)return -1;
    struct lk_battery_sample s={0};unsigned temp,current,average,flags;
    const unsigned regs[]={0x2c,6,8,0xc,0x14,0xa,0x10,0x12,0x3c,0x2a};
    unsigned *fields[]={&s.soc,&temp,&s.voltage_mv,&current,&average,&flags,
        &s.remaining_mah,&s.full_mah,&s.design_mah,&s.cycles};
    for(unsigned i=0;i<10;++i){
        if(word(b,address,regs[i],fields[i])){status->failed_register=regs[i];return -1;}
        ++status->completed;
    }
    s.temperature_decic=(int)temp-2730;
    /* SBS signed current is positive into the battery; IOPMPowerSource uses
     * that same convention. Linux POWER_SUPPLY inverts it in its adapter. */
    s.current_ma=(int)(current&0x7fff)-(int)(current&0x8000);
    s.average_ma=(int)(average&0x7fff)-(int)(average&0x8000);
    s.full=(flags&(1U<<5))!=0;
    status->invalid_fields=(s.soc>100 ? 1U:0) |
       (s.voltage_mv<2000 || s.voltage_mv>5000 ? 2U:0) |
       (s.temperature_decic < -400 || s.temperature_decic>850 ? 4U:0) |
       (!s.full_mah || s.full_mah>20000 ? 8U:0) |
       (!s.design_mah || s.design_mah>20000 ? 16U:0) |
       (s.remaining_mah>s.full_mah+s.full_mah/5 ? 32U:0);
    if(status->invalid_fields)return -1;
    *out=s;return 0;
}
