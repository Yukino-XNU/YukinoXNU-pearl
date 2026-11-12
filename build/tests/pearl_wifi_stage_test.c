/* SPDX-License-Identifier: MIT */
#include <lk/pearl_wifi_stage.h>
#include <assert.h>
#include <openssl/sha.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static unsigned char *load(const char *path,unsigned *size)
{FILE *f=fopen(path,"rb");assert(f&&!fseek(f,0,SEEK_END));long n=ftell(f);assert(n>0&&n<3000000);rewind(f);unsigned char *p=malloc(n);assert(p&&fread(p,1,n,f)==(unsigned)n);fclose(f);*size=n;return p;}
static int hash(void *unused,const void *data,lk_u32 n,const unsigned char pin[32])
{(void)unused;unsigned char digest[32];assert(SHA256(data,n,digest));return memcmp(digest,pin,32)?-1:0;}
struct model {
    unsigned char *emi;
    unsigned gates,writes,reads,bytes,fail_gate,fail_write,fail_read,corrupt_read;
};
static int ready(void *arg)
{struct model *m=arg;return ++m->gates!=m->fail_gate;}
static int write_emi(void *arg,lk_u32 off,const unsigned char *p,unsigned n)
{
    struct model *m=arg;assert(n&&n<=512&&off<PEARL_WIFI_EMI_USABLE&&n<=PEARL_WIFI_EMI_USABLE-off);
    if(++m->writes==m->fail_write)return -1;
    memcpy(m->emi+off,p,n);m->bytes+=n;return 0;
}
static int read_emi(void *arg,lk_u32 off,unsigned char *p,unsigned n)
{struct model *m=arg;assert(n&&n<=512&&off<PEARL_WIFI_EMI_USABLE&&n<=PEARL_WIFI_EMI_USABLE-off);
    if(++m->reads==m->fail_read)return -1;
    memcpy(p,m->emi+off,n);if(m->reads==m->corrupt_read)p[n/2]^=1;return 0;}
static void put32(unsigned char *p,unsigned n)
{for(unsigned i=0;i<4;++i)p[i]=n>>(8*i);}
int main(int argc,char **argv)
{
    assert(argc==2);unsigned size;unsigned char *data=load(argv[1],&size),*copy=malloc(size);assert(copy);
    struct pearl_wifi_files files;assert(!pearl_wifi_files_open(data,size,hash,NULL,&files));
    struct pearl_wifi_emi_plan plan;assert(!pearl_wifi_emi_prepare(files.rom,files.rom_bytes,files.ram,files.ram_bytes,PEARL_WIFI_EMI_USABLE,&plan));
    assert(plan.count==4);
    for(unsigned mode=0;mode<19;++mode){
        memcpy(copy,data,size);unsigned bytes=size;
        if(mode==0)copy[0]^=1;
        if(mode==1)copy[8]=2;
        if(mode==2)copy[12]=3;
        if(mode==3)copy[16]^=1;
        if(mode==4)copy[20]=1;
        if(mode==5)copy[32]=2;
        if(mode==6)put32(copy+36,127);
        if(mode==7)put32(copy+36,size+1);
        if(mode==8)put32(copy+40,479639);
        if(mode==9)copy[44]=1;
        if(mode==10)copy[48]^=1;
        if(mode==11)put32(copy+84,128);
        if(mode==12)put32(copy+84,0xfffffff0);
        if(mode==13)copy[128]^=1;
        if(mode==14)copy[size-1]^=1;
        if(mode==15)bytes=127;
        if(mode==16)bytes=size-1;
        if(mode==17)copy[84]|=1;
        if(mode==18)copy[80]=1;
        struct pearl_wifi_files out,before;memset(&out,0x5a,sizeof(out));before=out;
        assert(pearl_wifi_files_open(copy,bytes,hash,NULL,&out)<0&&!memcmp(&out,&before,sizeof(out)));
    }
    struct pearl_wifi_memory memory={{0x8e500000,0x7e0000},{0x8ece0000,0x20000},{0x8e500000,0x800000},{0xbd000000,0x1400000}};
    struct lk_memory_map map={.banks={{0x40000000,0x300000000ULL}},.bank_count=1,.reserved_count=2,.usable={{0x42000000,0x100000}},.usable_count=1};
    map.reserved[0]=memory.reservation;map.reserved[1]=memory.dma;
    unsigned char *guard=malloc(0x800000+128),*expected=malloc(0x800000);assert(guard&&expected);
    memset(guard,0xa5,0x800000+128);memset(expected,0xa5,0x800000);
    struct model m={.emi=guard+64};struct pearl_wifi_stage_io io={&m,ready,write_emi,read_emi};
    struct pearl_wifi_stage_result result;
    assert(!pearl_wifi_emi_stage(&plan,&memory,&map,&io,&result));
    assert(result.segments==4&&result.bytes==1431048&&m.writes==m.reads&&m.gates==2*m.writes);
    unsigned chunks=m.writes;
    for(unsigned i=0;i<4;++i)memcpy(expected+plan.segment[i].offset,plan.segment[i].data,plan.segment[i].size);
    assert(!memcmp(m.emi,expected,0x800000)); /* includes all gaps and SCP tail */
    for(unsigned i=0;i<64;++i)assert(guard[i]==0xa5&&guard[64+0x800000+i]==0xa5);
    /* First/middle/last faults; a failed gate never permits more I/O. */
    unsigned positions[]={1,2,938,chunks/2,chunks};
    for(unsigned mode=0;mode<5;++mode)for(unsigned pos=0;pos<5;++pos){
        memset(guard,0xa5,0x800000+128);m=(struct model){.emi=guard+64};unsigned n=positions[pos];
        if(mode==0)m.fail_gate=2*n-1;
        if(mode==1)m.fail_gate=2*n;
        if(mode==2)m.fail_write=n;
        if(mode==3)m.fail_read=n;
        if(mode==4)m.corrupt_read=n;
        assert(pearl_wifi_emi_stage(&plan,&memory,&map,&io,&result)==-2&&result.segments<4);
        if(mode==0)assert(m.writes==n-1&&m.reads==n-1);
        if(mode==1||mode==2)assert(m.writes==n&&m.reads==n-1);
        if(mode==3||mode==4)assert(m.writes==n&&m.reads==n);
    }
    for(unsigned mode=0;mode<8;++mode){
        struct pearl_wifi_emi_plan p=plan;struct pearl_wifi_memory mem=memory;struct lk_memory_map bad=map;
        if(mode==0)p.count=3;
        if(mode==1)p.segment[0].data=NULL;
        if(mode==2)p.segment[3].offset=mem.emi.size;
        if(mode==3)p.segment[2].offset=p.segment[0].offset;
        if(mode==4)bad.usable[0]=memory.emi;
        if(mode==5)bad.reserved_count=1;
        if(mode==6)mem.scp.base-=16;
        if(mode==7)mem.emi.size+=0x20000;
        m=(struct model){.emi=guard+64};
        assert(pearl_wifi_emi_stage(&p,&mem,&bad,&io,&result)<0&&!m.writes&&!m.reads&&!m.gates);
    }
    free(data);free(copy);free(guard);free(expected);
    puts("PASS: pinned real ROM/RAM;19 malformed bundles;4 spans/1431048 bytes and untouched gaps/SCP;25 gate/I/O/readback faults;8 invalid ownership/plans rejected before writes");
}
