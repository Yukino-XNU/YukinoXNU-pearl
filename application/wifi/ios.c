/* Original bounded wire encoding. 20H392 IO80211 ioctl disassembly is the
 * authoritative request ABI; public Airport headers cross-check field IDs.
 * This control frontend reports INIT until real station association exists. */
#include <lk/wifi_ios.h>
#include <lk/wifi_scan.h>
static void put(unsigned char *p,unsigned n){for(unsigned i=0;i<4;++i)p[i]=(unsigned char)(n>>(8*i));}
static unsigned get(const unsigned char *p){return p[0]|(unsigned)p[1]<<8|(unsigned)p[2]<<16|(unsigned)p[3]<<24;}
int lk_wifi_ios_get(const struct lk_wifi_ios_state *s,unsigned type,void *output,unsigned capacity,unsigned *used)
{
    if(!s || !output || !used || capacity>LK_WIFI_IOS_DATA_MAX)return 22;
    /* 20H392 also asks COUNTRY_CODE as a three-byte country string.
     * Preserve the versioned eight-byte form for existing callers. */
    if(type==51&&capacity==3){
        unsigned char *country=output;
        country[0]=s->country[0];country[1]=s->country[1];country[2]=0;
        *used=3;return 0;
    }
    /* Only opt in for the live backend's existing CN scan/domain profile.
     * Other boards and unknown countries keep their original 11 channels. */
    unsigned dual=s->scan_dualband && s->country[0]=='C' && s->country[1]=='N';
    unsigned channel_count=dual?22U:11U;
    unsigned n;
    switch(type){
    case 12:n=13;break; /* iOS16 passes the raw 13-byte bitmap, without a version. */
    case 13:case 15:n=8;break;
    case 19:n=24;break; /* version, num_radios, four power states */
    case 27:n=8+channel_count*12;break;
    case 51:n=8;break;
    case 1:case 4:case 8:case 9:case 16:case 17:return 6; /* no associated station */
    default:return 45;
    }
    if(capacity<n)return 22;
    unsigned char *p=output;for(unsigned i=0;i<n;++i)p[i]=0;
    if(type!=12)put(p,1);
    if(type==15)put(p+4,1); /* station only */
    if(type==19){put(p+4,1);put(p+8,s->enabled!=0);}
    if(type==51){p[4]=s->country[0];p[5]=s->country[1];}
    if(type==27){
        static const unsigned char five[]={36,40,44,48,149,153,157,161,165};
        put(p+4,channel_count);
        for(unsigned i=0;i<channel_count;++i){
            unsigned ch=i<(dual?13U:11U)?i+1:five[i-13];
            put(p+8+i*12,1);put(p+12+i*12,ch);
            put(p+16+i*12,2U|(lk_wifi_scan_band(ch)==2?16U:8U));
        }
    }
    /* __BindToInterfaceWithIOCTL points GET12 directly at handle+0x50,
     * length13. A version word here shifts WPA2 out of the capability map
     * and makes iOS discard encrypted scan results. Only advertise the
     * AES/AES-CCM and WPA2 capabilities implemented by the station engine. */
    if(type==12 && s->station){p[0]|=(1U<<2)|(1U<<3);p[1]|=1U<<6;}
    *used=n;return 0;
}
int lk_wifi_ios_power(const void *input,unsigned size,unsigned *enabled)
{
    if(!input || !enabled || size!=24)return 22;
    const unsigned char *p=input;
    unsigned radios=get(p+4),power=get(p+8);
    if(get(p)!=1 || !radios || radios>4 || power>1)return 22;
    for(unsigned i=1;i<4;++i)if(get(p+8+i*4)!=(i<radios ? power:0))return 22;
    *enabled=get(p+8);return 0;
}
int lk_wifi_ios_scan(const void *input,unsigned size)
{
    if(!input || size!=LK_WIFI_IOS_SCAN_BYTES)return 22;
    const unsigned char *p=input;
    /* Original iOS16 __getScanData: common header and 400 channel slots,
     * followed by extended filters. Listen-only scans cannot probe hidden SSIDs. */
    if(get(p)!=1 || get(p+16)>32 || get(p+52)>4 || get(p+68)>400)return 22;
    for(unsigned i=0;i<get(p+68);++i){
        unsigned channel=get(p+72+i*12+4);
        if(!channel || channel>233)return 22;
    }
    return 0;
}
unsigned lk_wifi_ios_media_size(lk_u64 command)
{
    unsigned size=(unsigned)(command>>16)&0x1fff;
    unsigned low=(unsigned)command&0xffff;
    return command>>32 || (command&0xe0000000U)!=0xc0000000U ||
        (low!=0x6938 && low!=0x6948) || (size!=40 && size!=44 && size!=48) ? 0:size;
}
int lk_wifi_ios_media(void *request,unsigned size,lk_u64 *address,unsigned *copy_bytes)
{
    if(!request || !address || !copy_bytes || (size!=40 && size!=44 && size!=48))return 22;
    unsigned char *p=request;unsigned count=get(p+32);
    if(count>0x7fffffffU)return 22;
    unsigned offset=size==48 ? 40:36;
    lk_u64 pointer=get(p+offset);if(size!=40)pointer|=(lk_u64)get(p+offset+4)<<32;
    put(p+16,0x80);put(p+20,0);put(p+24,1);put(p+28,0x80);put(p+32,1);
    *address=pointer;*copy_bytes=pointer && count ? 4:0;return 0;
}
