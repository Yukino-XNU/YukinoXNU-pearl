#include <lk/pearl_wifi_memory.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static void put64(unsigned char *p,lk_u64 value){for(unsigned i=0;i<8;++i)p[i]=(unsigned char)(value>>(56-8*i));}
struct node {unsigned kind;const unsigned char *reg,*emi,*scp;};
struct change {struct node node[3];unsigned fields;lk_u64 base;};
static int edit(const struct lk_fdt_event *e,void *arg){
 struct change *s=arg;if(e->depth>2)return 0;struct node *n=&s->node[e->depth];
 if(e->type==LK_FDT_NODE_BEGIN)memset(n,0,sizeof(*n));
 else if(e->type==LK_FDT_PROPERTY){
  if(!strcmp(e->name,"compatible")){
   if(e->size==sizeof("mediatek,mt6895-consys")&&!memcmp(e->value,"mediatek,mt6895-consys",e->size))n->kind=1;
   if(e->size==sizeof("mediatek,consys_emi_reserved")&&!memcmp(e->value,"mediatek,consys_emi_reserved",e->size))n->kind=2;
  }
  if(!strcmp(e->name,"reg"))n->reg=e->value;
  if(!strcmp(e->name,"emi-addr"))n->emi=e->value;
  if(!strcmp(e->name,"scp-shm-addr"))n->scp=e->value;
 }else if(e->type==LK_FDT_NODE_END){
  if(n->kind==1){if(s->fields&1)put64((unsigned char *)n->emi,s->base);if(s->fields&2)put64((unsigned char *)n->scp,s->base+0x7e0000);}
  if(n->kind==2&&(s->fields&4))put64((unsigned char *)n->reg,s->base);
 }return 0;
}
int main(int argc,char **argv){
 assert(argc==2);FILE *f=fopen(argv[1],"rb");assert(f);assert(!fseek(f,0,SEEK_END));long len=ftell(f);rewind(f);
 unsigned char *data=malloc(len),*copy=malloc(len);assert(data&&copy&&fread(data,1,len,f)==(size_t)len);fclose(f);
 struct lk_fdt tree;struct pearl_wifi_memory memory;assert(!lk_fdt_open(data,len,&tree));
 assert(!pearl_wifi_memory_read(&tree,&memory));
 fprintf(stderr,"FDT EMI=%llx SCP=%llx DMA=%llx\n",(unsigned long long)memory.emi.base,(unsigned long long)memory.scp.base,(unsigned long long)memory.dma.base);
 assert(memory.emi.base==0x8e500000&&memory.emi.size==0x7e0000&&memory.scp.base==0x8ece0000);
 assert(memory.reservation.size==0x800000&&memory.dma.base==0xbd000000&&memory.dma.size==0x1400000);
 struct lk_memory_map map={.bank_count=1,.reserved_count=2,.usable_count=1,
  .banks={{0x40000000,0x300000000ULL}},.usable={{0xa0000000,0x1000000}}};
 map.reserved[0]=memory.reservation;map.reserved[1]=memory.dma;assert(!pearl_wifi_memory_owned(&map,&memory));
 map.usable[0]=memory.emi;assert(pearl_wifi_memory_owned(&map,&memory)<0);map.usable_count=0;
 map.reserved_count=1;assert(pearl_wifi_memory_owned(&map,&memory)<0);map.reserved_count=2;
 for(unsigned fields=1;fields<=7;fields+=2){
  memcpy(copy,data,len);assert(!lk_fdt_open(copy,len,&tree));struct change c={.fields=fields,.base=0x8f800000};assert(!lk_fdt_visit(&tree,edit,&c));
  struct pearl_wifi_memory out,before;memset(&out,0x55,sizeof(out));before=out;int status=pearl_wifi_memory_read(&tree,&out);
  if(fields!=7)assert(status<0&&!memcmp(&out,&before,sizeof(out)));
  else {
   assert(!status&&out.emi.base==0x8f800000&&out.scp.base==0x8ffe0000);
   assert(pearl_wifi_memory_owned(&map,&out)<0);map.reserved[0]=out.reservation;
   assert(!pearl_wifi_memory_owned(&map,&out));map.banks[0].size=0x1000000;
   assert(pearl_wifi_memory_owned(&map,&out)<0);
  }
 }
 free(data);free(copy);puts("Wi-Fi: real FDT, changed per-boot bases, SCP/outer consistency, exact DMA reservation and LK exclusion checks PASS");
}
