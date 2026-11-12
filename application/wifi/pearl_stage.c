/* SPDX-License-Identifier: MIT */
#include <lk/pearl_wifi_stage.h>
static int same(const void *a,const void *b,unsigned n)
{const unsigned char *p=a,*q=b;for(unsigned i=0;i<n;++i)if(p[i]!=q[i])return 0;return 1;}
static const unsigned char pins[2][32] = {
 {0xc9,0xe1,0x44,0x22,0xda,0x83,0x33,0x64,0x92,0x82,0x0d,0xb1,0xa6,0x1f,0x61,0x22,0x7b,0x94,0xb6,0xeb,0x1e,0x3f,0xfc,0xd0,0x2f,0xc6,0xbf,0x70,0x74,0x2b,0xb6,0xad},
 {0x79,0x1b,0xef,0xa0,0xc6,0x35,0x04,0x69,0xa0,0xba,0xf2,0x06,0xce,0xdd,0x22,0xbe,0x79,0xbc,0xda,0xa8,0x32,0x90,0xb9,0x61,0x4f,0x69,0x10,0xf9,0x66,0x57,0xa6,0xbd}
};
static lk_u32 le32(const unsigned char *p)
{return p[0]|(lk_u32)p[1]<<8|(lk_u32)p[2]<<16|(lk_u32)p[3]<<24;}
int pearl_wifi_files_open(const void *bytes,lk_u64 length,
    int (*verify)(void *,const void *,lk_u32,const unsigned char[32]),void *context,
    struct pearl_wifi_files *out)
{
    const unsigned char *p=bytes;const lk_u32 sizes[]={479640,1203356};
    if(!p||!verify||!out||length<128||length>2*1024*1024||!same(p,"PWLFW001",8)||
       le32(p+8)!=1||le32(p+12)!=2||le32(p+16)!=length)return -1;
    for(unsigned i=20;i<32;++i)if(p[i])return -1;
    const unsigned char *data[2];lk_u32 start[2],end[2];
    for(unsigned i=0;i<2;++i){
        const unsigned char *d=p+32+48*i;unsigned off=le32(d+4),size=le32(d+8);
        if(le32(d)!=i+1||size!=sizes[i]||off<128||(off&15)||off>length||size>length-off||
           le32(d+12)||!same(d+16,pins[i],32))return -1;
        start[i]=off;end[i]=off+size;data[i]=p+off;
        if(i&&start[i]<end[0]&&start[0]<end[i])return -1;
    }
    for(unsigned i=0;i<2;++i)if(verify(context,data[i],sizes[i],pins[i]))return -1;
    *out=(struct pearl_wifi_files){data[0],data[1],sizes[0],sizes[1]};return 0;
}
int pearl_wifi_emi_stage(const struct pearl_wifi_emi_plan *p,const struct pearl_wifi_memory *m,
    const struct lk_memory_map *map,const struct pearl_wifi_stage_io *io,
    struct pearl_wifi_stage_result *out)
{
    if(!p||!m||!map||!io||!out||!io->ready||!io->write||!io->read||p->count!=4||
       pearl_wifi_memory_owned(map,m))return -1;
    for(unsigned i=0;i<p->count;++i){
        const struct pearl_wifi_emi_segment *s=&p->segment[i];
        if(!s->data||!s->size||s->offset>m->emi.size||s->size>m->emi.size-s->offset)return -1;
        for(unsigned j=0;j<i;++j)if(s->offset<p->segment[j].offset+p->segment[j].size&&
            p->segment[j].offset<s->offset+s->size)return -1;
    }
    struct pearl_wifi_stage_result r={0};unsigned char check[512];
    for(unsigned i=0;i<p->count;++i){
        const struct pearl_wifi_emi_segment *s=&p->segment[i];
        r.failed_segment=i;
        for(unsigned at=0;at<s->size;){
            unsigned n=s->size-at;if(n>sizeof(check))n=sizeof(check);
            r.failed_offset=s->offset+at;
            if(!io->ready(io->context)||io->write(io->context,s->offset+at,s->data+at,n)||
               !io->ready(io->context)||io->read(io->context,s->offset+at,check,n)||
               !same(check,s->data+at,n)){*out=r;return -2;}
            r.bytes+=n;at+=n;
        }
        ++r.segments;
    }
    r.failed_segment=r.failed_offset=0;*out=r;return 0;
}
