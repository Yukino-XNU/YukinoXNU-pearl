/* Real ADT serialization and full-size canvas -> scanout copy, no MMIO. */
#include <lk/xnu.h>
#include <lk/adt.h>
#include <lk/endian.h>
#include <lk/fb_blit.h>
#include <lk/xnu_viewport.h>
#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

static unsigned property(const void *tree, unsigned size, const char *name)
{
    const void *value;lk_u32 bytes;
    assert(!lk_adt_lookup(tree,size,"/arm-io/disp0",name,&value,&bytes));
    assert(bytes==4);return lk_read_le32(value);
}
static void serialize(void)
{
    struct lk_framebuffer panel={0xfe14f000,0x1eb0000,1080,2460,4352,LK_PIXEL_ARGB8888};
    struct lk_xnu_io io={.soc={0x0c000000,0x240000},.gicd={0x0c000000,0x40000},
        .gicr={0x0c040000,0x200000},.framebuffer=&panel,.display_dpi=407};
    unsigned char tree[4096];struct lk_adt_writer w;lk_u32 bytes;
    for(unsigned mode=0;mode<3;++mode){
        if(mode){io.canvas_width=1125;io.canvas_height=mode==1?2436:2562;io.canvas_dpi=458;}
        assert(!lk_adt_init(&w,tree,sizeof(tree))&&!lk_adt_begin(&w,"device-tree"));
        assert(!lk_xnu_write_io(&w,&io)&&!lk_adt_end(&w)&&!lk_adt_finish(&w,&bytes));
        assert(property(tree,bytes,"canvas-width")== (mode?1125U:1080U));
        assert(property(tree,bytes,"canvas-height")== (mode?io.canvas_height:2460U));
        assert(property(tree,bytes,"framebuffer-pitch")== (mode?4544U:4352U));
        assert(property(tree,bytes,"display-dpi")== (mode?458U:407U));
        assert(property(tree,bytes,"scanout-width")==1080&&property(tree,bytes,"scanout-height")==2460);
        assert(property(tree,bytes,"scanout-pitch")==4352&&property(tree,bytes,"physical-dpi")==407);
        const void *reg;lk_u32 length;
        assert(!lk_adt_lookup(tree,bytes,"/arm-io/disp0","reg",&reg,&length)&&length==16);
        assert(lk_read_le64(reg)==panel.base&&lk_read_le64((const unsigned char *)reg+8)==panel.size);
    }
    for(unsigned mode=0;mode<5;++mode){
        struct lk_xnu_io bad=io;
        if(mode==0)bad.canvas_height=0;
        if(mode==1)bad.canvas_width=16385;
        if(mode==2)bad.canvas_dpi=1001;
        if(mode==3)bad.framebuffer=NULL;
        if(mode==4)bad.canvas_dpi=0;
        assert(!lk_adt_init(&w,tree,sizeof(tree))&&!lk_adt_begin(&w,"device-tree"));
        unsigned before=w.used;assert(lk_xnu_write_io(&w,&bad)<0&&w.used==before);
    }
}
static void pixels(int full_canvas, unsigned sh)
{
    const unsigned sw=1125,sp=4544,dw=1080,dh=2460,dp=4352,guard=64;
    unsigned char *in=malloc((size_t)sp*sh),*out=malloc(guard+(size_t)dp*dh+guard);
    unsigned char *scaled=malloc((size_t)dp*dh);
    assert(in&&out&&scaled);memset(in,0xcc,(size_t)sp*sh);memset(out,0xa5,guard+(size_t)dp*dh+guard);
    memset(scaled,0x77,(size_t)dp*dh);
    for(unsigned y=0;y<sh;++y)for(unsigned x=0;x<sw;++x)
        *(unsigned *)(in+(size_t)y*sp+x*4)=0xff000000U|(y<<12)|x;
    struct lk_framebuffer src={(lk_uptr)in,(lk_u64)sp*sh,sw,sh,sp,LK_PIXEL_XRGB8888};
    struct lk_framebuffer dst={(lk_uptr)scaled,(lk_u64)dp*dh,dw,dh,dp,LK_PIXEL_XRGB8888};
    struct lk_xnu_viewport v;
    assert(!(full_canvas ? lk_xnu_viewport_panel:lk_xnu_viewport_fill)(dw,dh,sw,sh,&v));
    if(full_canvas)assert(v.width==dw&&v.height==dh&&!v.x&&!v.y);
    else assert(v.width==1137&&v.height==2460&&v.x==-28&&!v.y);
    assert(lk_fb_blit_scaled(&dst,&src,0,0,sw,sh,v.x,v.y,v.width,v.height,0)==1);
    for(unsigned y=0;y<dh;++y)memcpy(out+guard+(size_t)y*dp,scaled+(size_t)y*dp,dw*4);
    for(unsigned y=0;y<dh;++y){
        unsigned sy=(lk_u64)(y-v.y)*sh/v.height;
        for(unsigned x=0;x<dw;++x){
            unsigned sx=(lk_u64)(x-v.x)*sw/v.width;
            assert(*(unsigned *)(out+guard+(size_t)y*dp+x*4)==(0xff000000U|(sy<<12)|sx));
            /* HID's actual normalized coordinates and scaled image agree
             * to at most one logical pixel, including edges and center. */
            unsigned nx=lk_xnu_viewport_axis(x,dw,dw,v.x,v.width);
            unsigned ny=lk_xnu_viewport_axis(y,dh,dh,v.y,v.height);
            unsigned tx=(lk_u64)nx*sw>>16,ty=(lk_u64)ny*sh>>16;
            assert(tx<=sx&&sx-tx<=1&&ty<=sy&&sy-ty<=1);
            unsigned px=lk_xnu_viewport_pixel(nx,dw,v.x,v.width);
            unsigned py=lk_xnu_viewport_pixel(ny,dh,v.y,v.height);
            assert(px<=x&&x-px<=1&&py<=y&&y-py<=1);
        }
        for(unsigned off=dw*4;off<dp;++off)assert(out[guard+(size_t)y*dp+off]==0xa5);
    }
    for(unsigned n=0;n<guard;++n)assert(out[n]==0xa5&&out[guard+(size_t)dp*dh+n]==0xa5);
    free(in);free(out);free(scaled);
}
static void geometry(void)
{
    struct lk_xnu_viewport v;
    assert(!lk_xnu_viewport_fill(1080,2460,1080,2460,&v));
    assert(!v.x&&!v.y&&v.width==1080&&v.height==2460);
    for(unsigned p=0;p<1080;++p)
        assert(lk_xnu_viewport_axis(p,1080,1080,0,1080)==((lk_u64)p<<16)/1080);
    assert(!lk_xnu_viewport_fill(2460,1080,2436,1125,&v));
    assert(!v.x&&v.y==-28&&v.width==2460&&v.height==1137);
    assert(!lk_xnu_viewport_fill(1080,2460,1125,2436,&v));
    for(unsigned p=0;p<10800;++p){
        unsigned normalized=lk_xnu_viewport_axis(p,10800,1080,v.x,v.width);
        unsigned expected=((lk_u64)p*1080+(lk_u64)28*10800)*65536/(10800ULL*1137);
        assert(normalized==expected);
    }
    assert(lk_xnu_viewport_fill(0,2460,1125,2436,&v)<0);
    assert(lk_xnu_viewport_fill(1080,0,1125,2436,&v)<0);
    assert(lk_xnu_viewport_fill(1080,2460,0,2436,&v)<0);
    assert(lk_xnu_viewport_fill(1080,2460,1125,0,&v)<0);
    assert(lk_xnu_viewport_fill(16385,2460,1125,2436,&v)<0);
    assert(lk_xnu_viewport_fill(1080,2460,1125,2436,NULL)<0);
}
static void formats(void)
{
    /* Aligned word path and deliberately unaligned byte fallback must agree
     * on clipping, RGBA/BGRA conversion and premultiplied alpha. */
    unsigned char source[256],output[512];
    for(unsigned unaligned=0;unaligned<2;++unaligned)
    for(unsigned reverse=0;reverse<2;++reverse)
    for(unsigned blend=0;blend<2;++blend){
        unsigned sp=16+unaligned,dp=32+unaligned;
        memset(source,0xcc,sizeof(source));memset(output,50,sizeof(output));
        unsigned char *in=source+unaligned,*out=output+unaligned;
        for(unsigned y=0;y<4;++y)for(unsigned x=0;x<4;++x){
            unsigned char *p=in+y*sp+x*4;p[0]=10+x;p[1]=20+y;p[2]=30+x+y;p[3]=128;
        }
        struct lk_framebuffer s={(lk_uptr)in,(lk_u64)sp*4,4,4,sp,reverse?LK_PIXEL_ABGR8888:LK_PIXEL_ARGB8888};
        struct lk_framebuffer d={(lk_uptr)out,(lk_u64)dp*6,6,6,dp,LK_PIXEL_XRGB8888};
        assert(lk_fb_blit_scaled(&d,&s,0,0,4,4,-1,-1,7,7,blend)==1);
        for(unsigned y=0;y<6;++y)for(unsigned x=0;x<6;++x){
            unsigned sx=(x+1)*4/7,sy=(y+1)*4/7;
            const unsigned char *p=in+sy*sp+sx*4;unsigned char *q=out+y*dp+x*4;
            for(unsigned c=0;c<3;++c)assert(q[c]==p[reverse?2-c:c]+(blend?(50*127+127)/255:0));
            assert(q[3]==255);
        }
        for(unsigned y=0;y<6;++y)for(unsigned x=24;x<dp;++x)assert(out[y*dp+x]==50);
    }
}
int main(void)
{
    serialize();pixels(0,2436);pixels(1,2436);pixels(1,2562);formats();geometry();puts("Pearl display: original and panel-ratio canvas pixels, inverse input, formats, stride and guards PASS");
}
