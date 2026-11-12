#include <lk/pearl_wifi_firmware.h>
#include <lk/wifi_nvram.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static unsigned char *load(const char *path,unsigned *size){
 FILE *f=fopen(path,"rb");assert(f);assert(!fseek(f,0,SEEK_END));long n=ftell(f);assert(n>0);*size=(unsigned)n;rewind(f);
 unsigned char *b=malloc(*size);assert(b&&fread(b,1,*size,f)==*size);fclose(f);return b;
}
int main(int argc,char **argv){
 assert(argc==4);unsigned rs,fs,ns;unsigned char *rom=load(argv[1],&rs),*ram=load(argv[2],&fs),*nvram=load(argv[3],&ns);
 struct pearl_wifi_emi_plan plan;assert(!pearl_wifi_emi_prepare(rom,rs,ram,fs,PEARL_WIFI_EMI_USABLE,&plan));
 assert(plan.count==4&&plan.ram.count==6);
 const unsigned offsets[]={0x380000,0x4954e0,0x4ad400,0x5f2400},lengths[]={479592,16,747584,203856};
 unsigned char *guard=malloc(64+PEARL_WIFI_EMI_USABLE+64);assert(guard);memset(guard,0xa5,64+PEARL_WIFI_EMI_USABLE+64);
 for(unsigned i=0;i<4;++i){assert(plan.segment[i].offset==offsets[i]&&plan.segment[i].size==lengths[i]);memcpy(guard+64+offsets[i],plan.segment[i].data,lengths[i]);}
 for(unsigned off=0;off<PEARL_WIFI_EMI_USABLE;++off){
  unsigned expected=0xa5;
  for(unsigned i=0;i<4;++i)if(off>=offsets[i]&&off-offsets[i]<lengths[i])expected=plan.segment[i].data[off-offsets[i]];
  assert(guard[64+off]==expected);
 }
 for(unsigned i=0;i<64;++i)assert(guard[i]==0xa5&&guard[64+PEARL_WIFI_EMI_USABLE+i]==0xa5);
 struct lk_wifi_nvram n;assert(!lk_wifi_nvram_open(nvram,ns,&n));
 assert(n.size==6146&&n.version==7&&n.peer_version==10&&n.tags==22&&n.used==4783);
 /* Metadata decoding is shared with the verified shipping layout. The
  * MT6639 UNI packet constructor is NOT used for SOC7 legacy commands. */
 printf("SOC7_0: real Android ROM+RAM4 EMI spans/6 regions; all owned bytes+guards; factory NVRAM6146 bytes/22 tags PASS\n");
 for(unsigned mode=0;mode<12;++mode){
  struct pearl_wifi_emi_plan bad,before;memset(&bad,0x55,sizeof(bad));before=bad;
  unsigned len=rs,flen=fs,limit=PEARL_WIFI_EMI_USABLE;unsigned index=0;unsigned char saved=rom[0];
  if(mode<6){const unsigned indexes[]={16,20,22,24,28,0};index=indexes[mode];saved=rom[index];rom[index]=mode==5?'x':rom[index]^1;}
  if(mode==6)len=47;
  if(mode==7)flen=35;
  if(mode==8)limit=0x3f0000;
  if(mode==9)limit=0x800000;
  unsigned tail=fs-36-40*6+40*3;
  unsigned char byte=ram[tail+19];if(mode==10)ram[tail+19]=0xe0;
  unsigned char chip=ram[fs-36];if(mode==11)ram[fs-36]=0;
  assert(pearl_wifi_emi_prepare(rom,len,ram,flen,limit,&bad)<0&&!memcmp(&bad,&before,sizeof(bad)));
  if(mode<6)rom[index]=saved;
  ram[tail+19]=byte;ram[fs-36]=chip;
 }
 free(guard);free(rom);free(ram);free(nvram);
}
