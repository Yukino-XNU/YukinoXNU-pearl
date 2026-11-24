/* SPDX-License-Identifier: MIT */
#include <lk/pearl_wifi_memory.h>
#include <lk/memory.h>
struct node {
    const unsigned char *reg,*emi,*emi_size,*scp,*scp_size;
    unsigned reg_size,seen,kind,enabled,reserved,dma;
    unsigned emi_bytes,emi_size_bytes,scp_bytes,scp_size_bytes;
};
struct state {
    struct node node[3];struct pearl_wifi_memory result;
    unsigned root_cells,consys,reservation,dma;
};
static lk_u32 be32(const unsigned char *p)
{return (lk_u32)p[0]<<24|(lk_u32)p[1]<<16|(lk_u32)p[2]<<8|p[3];}
static lk_u64 be64(const unsigned char *p){return (lk_u64)be32(p)<<32|be32(p+4);}
static int equal(const char *a,const char *b)
{while(*a&&*a==*b){++a;++b;}return *a==*b;}
static int text(const struct lk_fdt_event *e,const char *wanted)
{
    unsigned at=0;while(wanted[at]&&at<e->size&&e->value[at]==(unsigned char)wanted[at])++at;
    return !wanted[at]&&at+1==e->size&&!e->value[at];
}
static int suffix(const char *s,const char *tail)
{
    unsigned a=0,b=0;while(s[a])++a;while(tail[b])++b;
    return a>=b&&equal(s+a-b,tail);
}
static int compatible(const unsigned char *p,unsigned bytes,unsigned *kind)
{
    for(unsigned at=0;at<bytes;){
        unsigned end=at;while(end<bytes&&p[end])++end;if(end==bytes)return -1;
        unsigned value=equal((const char *)p+at,"mediatek,mt6895-consys")?1:
            equal((const char *)p+at,"mediatek,consys_emi_reserved")?2:0;
        if(value){if(*kind)return -1;*kind=value;}
        at=end+1;
    }
    return 0;
}
static int visit(const struct lk_fdt_event *e,void *context)
{
    struct state *s=context;if(e->depth>2)return 0;
    struct node *n=&s->node[e->depth];
    if(e->type==LK_FDT_NODE_BEGIN){
        memset(n,0,sizeof(*n));n->enabled=1;
        n->reserved=e->depth==1&&equal(e->name,"reserved-memory");
        n->dma=e->depth==2&&s->node[1].reserved&&suffix(e->name,"wifi-reserve-memory_dma");
    }else if(e->type==LK_FDT_PROPERTY){
        unsigned bit=0;const unsigned char **target=0;unsigned *length=0;
        if(!e->depth&&(equal(e->name,"#address-cells")||equal(e->name,"#size-cells"))){
            unsigned mask=equal(e->name,"#address-cells")?1:2;
            if((s->root_cells&mask)||e->size!=4||be32(e->value)!=2)return -1;
            s->root_cells|=mask;return 0;
        }
        if(equal(e->name,"compatible")){if(n->seen&1)return -1;n->seen|=1;return compatible(e->value,e->size,&n->kind);}
        if(equal(e->name,"status")){
            if(n->seen&2)return -1;
            n->seen|=2;
            n->enabled=text(e,"okay")||text(e,"ok");return 0;
        }
        if(equal(e->name,"no-map")){if((n->seen&4)||e->size)return -1;n->seen|=4;return 0;}
        if(equal(e->name,"reg")){if(n->seen&8)return -1;n->seen|=8;n->reg=e->value;n->reg_size=e->size;return 0;}
        if(n->reserved&&(equal(e->name,"#address-cells")||equal(e->name,"#size-cells"))){
            unsigned mask=equal(e->name,"#address-cells")?256:512;
            if((n->seen&mask)||e->size!=4||be32(e->value)!=2)return -1;
            n->seen|=mask;
        }
        if(n->reserved&&equal(e->name,"ranges")){
            if((n->seen&1024)||e->size)return -1;
            n->seen|=1024;
        }
        if(equal(e->name,"emi-addr")){bit=16;target=&n->emi;length=&n->emi_bytes;}
        if(equal(e->name,"emi-size")){bit=32;target=&n->emi_size;length=&n->emi_size_bytes;}
        if(equal(e->name,"scp-shm-addr")){bit=64;target=&n->scp;length=&n->scp_bytes;}
        if(equal(e->name,"scp-shm-size")){bit=128;target=&n->scp_size;length=&n->scp_size_bytes;}
        if(target){if(n->seen&bit)return -1;n->seen|=bit;*target=e->value;*length=e->size;}
    }else if(e->type==LK_FDT_NODE_END&&n->enabled){
        if(e->depth==1&&n->kind==1){
            if(s->consys++||(n->seen&240)!=240||n->emi_bytes!=8||n->emi_size_bytes!=4||n->scp_bytes!=8||n->scp_size_bytes!=4)return -1;
            s->result.emi=(struct lk_memory_range){be64(n->emi),be32(n->emi_size)};
            s->result.scp=(struct lk_memory_range){be64(n->scp),be32(n->scp_size)};
        }
        if(e->depth==2&&s->node[1].reserved&&(n->kind==2||n->dma)){
            if(!(n->seen&4)||!n->reg||n->reg_size!=16)return -1;
            struct lk_memory_range r={be64(n->reg),be64(n->reg+8)};
            if(n->kind==2){if(s->reservation++)return -1;s->result.reservation=r;}
            if(n->dma){if(s->dma++)return -1;s->result.dma=r;}
        }
        if(n->reserved&&(n->seen&1792)!=1792)return -1;
    }
    return 0;
}
int pearl_wifi_memory_read(const struct lk_fdt *tree,struct pearl_wifi_memory *out)
{
    if(!tree||!out)return -1;
    struct state s={0};
    if(lk_fdt_visit(tree,visit,&s)||s.root_cells!=3||s.consys!=1||s.reservation!=1||s.dma!=1)return -1;
    if(pearl_wifi_memory_valid(&s.result))return -1;
    *out=s.result;return 0;
}

struct irq_node {
    const unsigned char *compat,*reg,*irqs;
    unsigned compat_bytes,reg_bytes,irq_bytes,seen,enabled;
    lk_u32 parent,phandle,cells;
};
struct irq_state {
    struct irq_node node;
    lk_u32 root_parent,gic_phandle,gic_cells,wifi_parent,intids[2];
    unsigned root_seen,gic,wifi;
};
static int has_compatible(const unsigned char *p,unsigned bytes,const char *wanted)
{
    int found=0;
    for(unsigned at=0;at<bytes;){
        unsigned end=at;while(end<bytes&&p[end])++end;
        if(end==bytes)return -1;
        if(equal((const char *)p+at,wanted))found=1;
        at=end+1;
    }
    return found;
}
static int irq_visit(const struct lk_fdt_event *e,void *context)
{
    struct irq_state *s=context;struct irq_node *n=&s->node;
    if(e->depth>1)return 0;
    if(!e->depth){
        if(e->type==LK_FDT_PROPERTY&&equal(e->name,"interrupt-parent")){
            if(s->root_seen++||e->size!=4||!(s->root_parent=be32(e->value)))return -1;
        }
        return 0;
    }
    if(e->type==LK_FDT_NODE_BEGIN){memset(n,0,sizeof(*n));n->enabled=1;}
    else if(e->type==LK_FDT_PROPERTY){
        unsigned bit=0;
        if(equal(e->name,"compatible")){bit=1;n->compat=e->value;n->compat_bytes=e->size;}
        else if(equal(e->name,"reg")){bit=2;n->reg=e->value;n->reg_bytes=e->size;}
        else if(equal(e->name,"interrupts")){bit=4;n->irqs=e->value;n->irq_bytes=e->size;}
        else if(equal(e->name,"status")){bit=8;n->enabled=text(e,"okay")||text(e,"ok");}
        else if(equal(e->name,"interrupt-parent")){bit=16;if(e->size!=4)return -1;n->parent=be32(e->value);if(!n->parent)return -1;}
        else if(equal(e->name,"phandle")){bit=32;if(e->size!=4)return -1;n->phandle=be32(e->value);}
        else if(equal(e->name,"#interrupt-cells")){bit=64;if(e->size!=4)return -1;n->cells=be32(e->value);}
        else if(equal(e->name,"interrupt-controller")){bit=128;if(e->size)return -1;}
        if(bit){if(n->seen&bit)return -1;n->seen|=bit;}
    }else if(e->type==LK_FDT_NODE_END&&n->enabled&&n->compat){
        int gic=has_compatible(n->compat,n->compat_bytes,"arm,gic-v3");
        int wifi=has_compatible(n->compat,n->compat_bytes,"mediatek,wifi");
        if(gic<0||wifi<0)return -1;
        if(gic){
            if(s->gic++||!(n->seen&128)||!n->phandle||n->cells!=4)return -1;
            s->gic_phandle=n->phandle;s->gic_cells=n->cells;
        }
        if(wifi){
            if(s->wifi++||n->reg_bytes!=16||be64(n->reg)!=0x18000000ULL||
               n->irq_bytes!=32)return -1;
            s->wifi_parent=n->parent;
            for(unsigned i=0;i<2;++i){
                const unsigned char *p=n->irqs+16*i;lk_u32 spi=be32(p+4);
                /* GICv3 four-cell SPI: type0, SPI number, level-high4,
                 * no PPI affinity. Never mask timers, SGIs or unrelated SPIs. */
                if(be32(p)||spi>=988||be32(p+8)!=4||be32(p+12))return -1;
                s->intids[i]=spi+32;
            }
            if(s->intids[0]==s->intids[1])return -1;
        }
    }
    return 0;
}
int pearl_wifi_irq_read(const struct lk_fdt *tree,lk_u32 intids[2])
{
    if(!tree||!intids)return -1;
    struct irq_state s={0};
    if(lk_fdt_visit(tree,irq_visit,&s)||s.gic!=1||s.wifi!=1||s.gic_cells!=4||
       (s.wifi_parent?s.wifi_parent:s.root_parent)!=s.gic_phandle)return -1;
    memcpy(intids,s.intids,sizeof(s.intids));return 0;
}
int pearl_wifi_memory_valid(const struct pearl_wifi_memory *r)
{
    if(!r)return -1;
    if(r->emi.size!=0x7e0000||r->scp.size!=0x20000||r->reservation.size!=0x800000||
       r->dma.size!=0x1400000||(r->emi.base&0xfffff)||(r->dma.base&16383)||
       r->reservation.base!=r->emi.base||!lk_memory_range_contains(&r->reservation,&r->emi)||
       !lk_memory_range_contains(&r->reservation,&r->scp)||r->scp.base!=r->emi.base+r->emi.size||
       (r->dma.base<r->reservation.base+r->reservation.size&&r->reservation.base<r->dma.base+r->dma.size)||
       r->dma.size>~(lk_u64)0-r->dma.base)return -1;
    return 0;
}
int pearl_wifi_memory_owned(const struct lk_memory_map *map,const struct pearl_wifi_memory *r)
{
    if(!map||pearl_wifi_memory_valid(r)||map->bank_count>LK_MEMORY_MAX_BANKS||map->reserved_count>LK_MEMORY_MAX_RESERVED||map->usable_count>LK_MEMORY_MAX_USABLE)return -1;
    if(!lk_memory_range_contains(&r->reservation,&r->emi)||!lk_memory_range_contains(&r->reservation,&r->scp))return -1;
    const struct lk_memory_range *ranges[]={&r->reservation,&r->dma};
    for(unsigned n=0;n<2;++n){
        unsigned bank=0,reserved=0;const struct lk_memory_range *p=ranges[n];
        for(unsigned i=0;i<map->bank_count;++i)bank|=lk_memory_range_contains(&map->banks[i],p);
        for(unsigned i=0;i<map->reserved_count;++i)reserved|=lk_memory_range_contains(&map->reserved[i],p);
        if(!bank||!reserved)return -1;
        for(unsigned i=0;i<map->usable_count;++i){
            const struct lk_memory_range *u=&map->usable[i];
            if(u->size>~(lk_u64)0-u->base||(p->base<u->base+u->size&&u->base<p->base+p->size))return -1;
        }
    }
    return 0;
}
