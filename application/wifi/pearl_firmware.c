/* SPDX-License-Identifier: GPL-2.0-only */
/* ROM_EMI_HEADER and wlanDownloadEMISection from shipping SOC7_0 driver. */
#include <lk/pearl_wifi_firmware.h>
static lk_u32 le32(const unsigned char *p)
{return p[0]|(lk_u32)p[1]<<8|(lk_u32)p[2]<<16|(lk_u32)p[3]<<24;}
static unsigned le16(const unsigned char *p){return p[0]|(unsigned)p[1]<<8;}
static int add(struct pearl_wifi_emi_plan *p,const unsigned char *data,
               lk_u32 offset,lk_u32 size,lk_u32 limit)
{
    if(!size || offset>limit || size>limit-offset || p->count==PEARL_WIFI_EMI_SEGMENTS)return -1;
    for(unsigned i=0;i<p->count;++i)
        if(offset<p->segment[i].offset+p->segment[i].size && p->segment[i].offset<offset+size)return -1;
    p->segment[p->count++]=(struct pearl_wifi_emi_segment){data,offset,size};return 0;
}
int pearl_wifi_emi_prepare(const void *rom,lk_u32 rom_bytes,
                           const void *ram,lk_u32 ram_bytes,lk_u32 emi_bytes,
                           struct pearl_wifi_emi_plan *out)
{
    if(!rom || !ram || !out || rom_bytes<=48 || rom_bytes>PEARL_WIFI_EMI_USABLE ||
       !emi_bytes || emi_bytes>PEARL_WIFI_EMI_USABLE)return -1;
    const unsigned char *r=rom,*f=ram;
    if(r[16]!='A'||r[17]!='L'||r[18]!='P'||r[19]!='S'||le16(r+20)!=0x108a||
       le16(r+22)!=0x108a||le32(r+24)!=0xf0380000||le32(r+28)!=0x04000000)return -1;
    for(unsigned i=0;i<14;++i)if(r[i]<'0'||r[i]>'9')return -1;
    struct pearl_wifi_emi_plan p={0};
    if(lk_wifi_connac_image(ram,ram_bytes,&p.ram)||p.ram.chip!=0x12||p.ram.eco!=0||p.ram.format!=2)return -1;
    if(add(&p,r+48,0x380000,rom_bytes-48,emi_bytes)||
       add(&p,r,0x4954e0,16,emi_bytes))return -1;
    for(unsigned i=0;i<p.ram.count;++i){
        const struct lk_wifi_region *s=&p.ram.regions[i];
        if((s->features&0x40)||!(s->features&0x80))continue;
        if((s->address&0xff000000)!=0xf0000000||
           add(&p,f+s->offset,s->address&0xffffff,s->size,emi_bytes))return -1;
    }
    *out=p;return 0;
}
