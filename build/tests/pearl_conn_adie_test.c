/* Compile with the extracted production A-die implementation. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
typedef uintptr_t vm_offset_t;
struct wifi_power {int unused;};
static const char *scenario;
static int conn_on=1,held,id_valid,rf_busy,pmic_writes,reset_asserted;
static unsigned takes,gives,rf_writes,analog_writes,steps;
static unsigned char pmic[6][8192],original_pmic[6][8192];
static uint32_t rf_values[4096];
struct bank {uintptr_t pa;uint32_t data[5120];};
static struct bank banks[24];static unsigned bank_count;
static int is(const char *s){return !strcmp(scenario,s);}
static vm_offset_t ml_io_map(uintptr_t,size_t);
static uint32_t wifi_read(vm_offset_t,unsigned);
static void wifi_write(vm_offset_t,unsigned,uint32_t);
static void delay(int);
static int wifi_conn_ready(struct wifi_power *p){(void)p;return conn_on;}
static int test_log(const char *,...);
static int yukino_pmif_open(uint64_t,uint64_t);
static int yukino_pmif_read(unsigned,unsigned,unsigned char *);
static int yukino_pmif_update(unsigned,unsigned,unsigned,unsigned);
#define pearl_wifi_log test_log
ACTUAL_SOURCE
static struct bank *bank_for(vm_offset_t base)
{
    for(unsigned i=0;i<bank_count;++i)if(base==(uintptr_t)banks[i].data)return &banks[i];
    abort();
}
static vm_offset_t ml_io_map(uintptr_t pa,size_t length)
{
    assert(length<=0x5000);
    if(is("map-rf")&&pa==WF_ADIE_RF_SPI_PHYS)return 0;
    for(unsigned i=0;i<bank_count;++i)if(banks[i].pa==pa)return (uintptr_t)banks[i].data;
    assert(bank_count<24);struct bank *b=&banks[bank_count++];b->pa=pa;
    if(pa==WF_ADIE_SYSRAM_PHYS)memset(b->data,0xd3,sizeof(b->data));
    if(pa==0x18011000)b->data[0x20/4]=0x13579bdf;
    if(pa==WF_ADIE_CFG_PHYS)b->data[0x10/4]=0xb; /* warm-boot reset is high */
    if(pa==WF_ADIE_GPIO_PHYS)b->data[0x450/4]=0x11111111;
    if(pa==0x18000000&&is("bgf-active"))b->data[0x20/4]=128;
    return (uintptr_t)b->data;
}
static int supplies_ready(void)
{
    return (pmic[4][MT6363_LDO_VRFIO18_CON0]&3)==1 &&
        (pmic[4][MT6363_LDO_VCN13_CON0]&3)==1 &&
        (pmic[5][MT6368_LDO_VCN33_1_CON0]&3)==1 &&
        (pmic[5][MT6368_LDO_VCN33_1_VOSEL]&15)==13 &&
        (pmic[5][MT6368_LDO_VCN33_2_CON0]&3)==1;
}
static uint32_t wifi_read(vm_offset_t base,unsigned off)
{
    assert(++steps<100000);assert(conn_on);struct bank *b=bank_for(base);assert(off<sizeof(b->data)&&!(off&3));
    if(b->pa==WF_ADIE_SEMA_PHYS&&off==WF_ADIE_SEMA_STA(WF_ADIE_SEMA_RFSPI)){
        if(is("sema-timeout")||(is("cal-sema-timeout")&&takes==1))return 0;
        assert(!held);held=1;++takes;return 1;
    }
    if(b->pa==WF_ADIE_RF_SPI_PHYS&&off==0)return rf_busy||(is("id-busy"))?32:0;
    if(b->pa==WF_ADIE_WT_SLP_PHYS&&off==0x120){
        if(is("clock-timeout")&&(b->data[off/4]&1))return b->data[off/4]|2;
        if(is("clock-release-timeout")&&id_valid&&!(b->data[off/4]&1))return 2;
    }
    if(is("pos3-readback")&&b->pa==0x18012000&&off==0x38)return 0;
    if(is("gpio-handoff")&&id_valid&&b->pa==WF_ADIE_GPIO_PHYS&&off==0x450)
        return b->data[off/4]&~0x00700000U;
    return b->data[off/4];
}
static void wifi_write(vm_offset_t base,unsigned off,uint32_t value)
{
    assert(++steps<100000);assert(conn_on);struct bank *b=bank_for(base);assert(off<sizeof(b->data)&&!(off&3));
    b->data[off/4]=value;
    if(b->pa==WF_ADIE_CFG_PHYS&&off==0x10){
        if(!(value&1))reset_asserted=1;
        else {assert(reset_asserted);assert(supplies_ready());}
    }
    if(b->pa==WF_ADIE_SEMA_PHYS&&off==WF_ADIE_SEMA_REL(WF_ADIE_SEMA_RFSPI)){
        assert(held);held=0;++gives;
    }
    if(b->pa==WF_ADIE_AFE_PHYS||b->pa==WF_ADIE_THERM_PHYS){assert(id_valid);++analog_writes;}
    if(b->pa==WF_ADIE_RF_SPI_PHYS&&off==0x54){
        assert(held);assert(reset_asserted);assert(supplies_ready());
        uint32_t command=b->data[0x50/4],address=command&4095;
        if((command&0xf000)==0xb000){
            uint32_t answer=rf_values[address];
            if(address==0x2c){
                answer=is("id-zero")?0:is("id-foreign")?0x66390001:0x66378a01;
                id_valid=(answer>>16)==0x6637;
            }
            b->data[0x58/4]=answer;
        }else{
            assert((command&0xf000)==0xa000&&id_valid);++rf_writes;
            rf_values[address]=value;
            if(is("spi-write-timeout"))rf_busy=1;
        }
    }
}
static void delay(int us){assert(us>0&&us<=1000);assert(++steps<100000);}
static int test_log(const char *format,...)
{
    char text[512];va_list args;va_start(args,format);int n=vsnprintf(text,sizeof(text),format,args);va_end(args);
    assert(n>0&&(size_t)n<sizeof(text));return n;
}
static int yukino_pmif_open(uint64_t pa,uint64_t size)
{assert(pa==0x1c804000&&size==4096);return is("pmif-open")?-1:0;}
static int yukino_pmif_read(unsigned slave,unsigned address,unsigned char *value)
{
    assert(slave<6&&address<8192);
    if(is("pmic-snapshot")&&!pmic_writes)return -1;
    if(address==MT6363_LDO_VRFIO18_MON&&slave==4)
        *value=is("monitor-off")?0:pmic[4][MT6363_LDO_VRFIO18_CON0]&1;
    else if(address==MT6363_LDO_VCN13_MON&&slave==4)*value=pmic[4][MT6363_LDO_VCN13_CON0]&1;
    else if(address==MT6368_LDO_VCN33_1_MON&&slave==5)
        *value=is("shared-monitor-off")?0:pmic[5][MT6368_LDO_VCN33_1_CON0]&1;
    else if(address==MT6368_LDO_VCN33_2_MON&&slave==5)*value=pmic[5][MT6368_LDO_VCN33_2_CON0]&1;
    else *value=pmic[slave][address];
    if(conn_on&&is("pmic-readback")&&pmic_writes==3)*value^=1;
    if(conn_on&&pmic_writes&&slave==5&&
       ((is("shared-vsel-readback")&&address==0x1db1)||
        (is("shared-enable-readback")&&address==0x1cc0)))*value^=1;
    return 0;
}
static int yukino_pmif_update(unsigned slave,unsigned address,unsigned mask,unsigned value)
{
    assert(slave<6&&address<8192);
    if(conn_on)assert(reset_asserted);
    ++pmic_writes;pmic[slave][address]=(pmic[slave][address]&~mask)|(value&mask);
    if(conn_on&&slave==5&&
       ((is("shared-vsel-write")&&address==0x1db1)||
        (is("shared-enable-write")&&address==0x1cc0)))return -1;
    return conn_on&&is("pmic-write")&&pmic_writes==3?-1:0;
}
int main(int argc,char **argv)
{
    assert(argc==2);scenario=argv[1];struct wifi_power p={0};
    assert(MT6368_LDO_VCN33_1_CON0==0x1cc0 && MT6368_LDO_VCN33_1_MON==0x1cc4 && MT6368_LDO_VCN33_1_VOSEL==0x1db1);
    memset(pmic,0xa0,sizeof(pmic));
    if(is("shared-preenabled")||is("shared-lowpower")){
        pmic[5][0x1cc0]=is("shared-lowpower")?0xb3:0xb1;pmic[5][0x1db1]=0xcd;
    }
    memcpy(original_pmic,pmic,sizeof(pmic));
    wifi_adie_enabled=1;assert(wifi_adie_enabled);
    wifi_adie_pos3=!is("legacy-clocks");
    int ok=wifi_adie_prep(&p);
    int expected=is("success")||is("legacy-clocks")||is("shared-preenabled")||is("shared-lowpower");assert(ok==expected);
    assert(!held&&takes==gives);
    if(expected){
        assert(id_valid&&rf_writes>20&&analog_writes>20);
        vm_offset_t sr=ml_io_map(WF_ADIE_SYSRAM_PHYS,WF_ADIE_SYSRAM_SIZE);
        assert(wifi_read(sr,WF_ADIE_RADIO_OFS)==8);
        assert(wifi_read(sr,WF_ADIE_ADIE_ID_OFS)==0x66378a01);
        assert(wifi_read(sr,WF_ADIE_CLKTYPE_OFS)==1);
        assert(wifi_read(sr,0x3820)==0x13579bdf);
    }
    if(is("id-zero")||is("id-foreign")||is("id-busy"))assert(!rf_writes&&!analog_writes);
    if(is("pmif-open")||is("pmic-snapshot")||is("pmic-write")||is("pmic-readback")||is("monitor-off"))
        assert(!rf_writes&&!analog_writes&&!takes);
    if(is("shared-monitor-off")||is("shared-vsel-write")||is("shared-enable-write")||
       is("shared-vsel-readback")||is("shared-enable-readback"))assert(!rf_writes&&!analog_writes&&!takes);
    if(is("bgf-active")){
        assert(!pmic_writes&&!takes&&!analog_writes);
        vm_offset_t sr=ml_io_map(WF_ADIE_SYSRAM_PHYS,WF_ADIE_SYSRAM_SIZE);
        assert(wifi_read(sr,WF_ADIE_RADIO_OFS)==0xd3d3d3d3);
    }
    if(takes || is("clock-timeout")){
        vm_offset_t gpio=ml_io_map(WF_ADIE_GPIO_PHYS,4096);
        uint32_t mode=bank_for(gpio)->data[0x450/4];
        assert((mode&0x00700000U)==0x00100000U);
    }
    /* Match the production outer cleanup: rails are restored only after
     * power/protection succeeded. Reserved PMIC bits must be preserved. */
    conn_on=0;assert(wifi_adie_supplies_restore());assert(wifi_adie_supplies_restore());
    assert(!memcmp(pmic,original_pmic,sizeof(pmic)));return 0;
}
