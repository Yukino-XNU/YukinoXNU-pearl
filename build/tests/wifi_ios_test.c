#include <lk/wifi_ios.h>
#include <assert.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
static unsigned get(const unsigned char *p){return p[0]|(unsigned)p[1]<<8|(unsigned)p[2]<<16|(unsigned)p[3]<<24;}
static void media(void)
{
    unsigned char raw[50];
    for(unsigned size=0;size<50;++size){
        unsigned long cmd=0xc0006938UL|((unsigned long)size<<16);
        assert(lk_wifi_ios_media_size(cmd)==(size==40 || size==44 || size==48 ? size:0));
        assert(!lk_wifi_ios_media_size(cmd^0x80000000UL));
        if(size!=40 && size!=44 && size!=48)continue;
        assert(lk_wifi_ios_media_size(cmd+16)==size); /* extended media */
        memset(raw,0,sizeof(raw));unsigned char *p=raw+1;p[size]=0xa5;
        lk_u64 address=99;unsigned count=99;
        assert(!lk_wifi_ios_media(p,size,&address,&count) && !address && !count);
        assert(get(p+16)==0x80 && !get(p+20) && get(p+24)==1 && get(p+28)==0x80 && get(p+32)==1);
        assert(p[size]==0xa5 && !raw[0]);
        unsigned offset=size==48 ? 40:36;p[offset]=0x44;p[offset+3]=0x11;
        if(size!=40)p[offset+4]=2;
        p[32]=2;
        assert(!lk_wifi_ios_media(p,size,&address,&count) && count==4 && address==(size==40 ? 0x11000044ULL:0x211000044ULL));
        memset(p+32,0xff,4);unsigned char before[48];memcpy(before,p,size);
        assert(lk_wifi_ios_media(p,size,&address,&count)==22 && !memcmp(p,before,size));
    }
}
static void channel_profile(void)
{
    unsigned char p[273];unsigned used;
    struct lk_wifi_ios_state state={.country={'C','N'}};
    assert(!lk_wifi_ios_get(&state,27,p,sizeof(p),&used)&&used==140&&get(p+4)==11);
    state.scan_dualband=1;
    for(unsigned cap=0;cap<272;++cap){
        memset(p,0xa5,sizeof(p));used=99;
        assert(lk_wifi_ios_get(&state,27,p,cap,&used)==22&&used==99&&p[0]==0xa5);
    }
    const unsigned char channels[]={1,2,3,4,5,6,7,8,9,10,11,12,13,36,40,44,48,149,153,157,161,165};
    memset(p,0xa5,sizeof(p));
    assert(!lk_wifi_ios_get(&state,27,p,272,&used)&&used==272&&get(p+4)==22&&p[272]==0xa5);
    for(unsigned i=0;i<sizeof(channels);++i){
        assert(get(p+8+12*i)==1&&get(p+12+12*i)==channels[i]);
        assert(get(p+16+12*i)==(channels[i]<=14?10U:18U));
    }
    state.country[0]='U';state.country[1]='S';
    assert(!lk_wifi_ios_get(&state,27,p,sizeof(p),&used)&&used==140&&get(p+4)==11);
    memset(state.country,0,2);
    assert(!lk_wifi_ios_get(&state,27,p,sizeof(p),&used)&&used==140&&get(p+4)==11);
}
int main(void)
{
    media();
    channel_profile();
    _Static_assert(sizeof(struct lk_wifi_ios_request)==40,"ioctl request");
    _Static_assert(offsetof(struct lk_wifi_ios_request,data)==32,"user pointer");
    unsigned char p[512];unsigned used=99;
    struct lk_wifi_ios_state state={.enabled=1,.country={'C','N'}};
    const unsigned types[]={12,13,15,19,51},lengths[]={13,8,8,24,8};
    for(unsigned i=0;i<5;++i){
        for(unsigned cap=0;cap<lengths[i];++cap){memset(p,0xa5,sizeof(p));used=99;
            if(types[i]==51&&cap==3){
                assert(!lk_wifi_ios_get(&state,51,p,cap,&used)&&used==3&&!memcmp(p,"CN\0",3)&&p[3]==0xa5);
                continue;
            }
            assert(lk_wifi_ios_get(&state,types[i],p,cap,&used)==22 && used==99 && p[0]==0xa5);}
        memset(p,0xa5,sizeof(p));assert(!lk_wifi_ios_get(&state,types[i],p,sizeof(p),&used) && used==lengths[i]);
        assert((types[i]==12 ? get(p)==0:get(p)==1) && p[used]==0xa5);
    }
    assert(!lk_wifi_ios_get(&state,12,p,13,&used));for(unsigned i=0;i<13;++i)assert(!p[i]);
    state.station=1;memset(p,0xa5,sizeof(p));
    assert(!lk_wifi_ios_get(&state,12,p,13,&used) && used==13 && p[13]==0xa5);
    assert(p[0]==0x0c && p[1]==0x40);for(unsigned i=2;i<13;++i)assert(!p[i]);
    assert(!lk_wifi_ios_get(&state,19,p,24,&used) && get(p+4)==1 && get(p+8)==1);
    unsigned enabled=99;assert(!lk_wifi_ios_power(p,24,&enabled) && enabled==1);
    for(unsigned size=0;size<24;++size)assert(lk_wifi_ios_power(p,size,&enabled)==22);
    p[4]=4;assert(lk_wifi_ios_power(p,24,&enabled)==22);p[4]=1;
    p[4]=4;p[12]=p[16]=p[20]=1;assert(!lk_wifi_ios_power(p,24,&enabled) && enabled==1);
    p[4]=1;p[12]=p[16]=p[20]=0;
    p[8]=2;assert(lk_wifi_ios_power(p,24,&enabled)==22);p[8]=0;
    assert(!lk_wifi_ios_power(p,24,&enabled) && !enabled);
    p[23]=1;assert(lk_wifi_ios_power(p,24,&enabled)==22);
    assert(lk_wifi_ios_get(&state,10,p,sizeof(p),&used)==45);
    assert(lk_wifi_ios_get(&state,20,p,sizeof(p),&used)==45);
    assert(lk_wifi_ios_get(&state,9,p,sizeof(p),&used)==6);
    puts("iOS16 ioctl layout, media40/44/48 bounds, inactive WiFi discovery, strict power requests passed");
}
