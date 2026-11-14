#include <lk/fb_blit.h>
#include <lk/memory.h>

static int valid(const struct lk_framebuffer *f)
{
    return f && f->base && f->size && f->size<=~(lk_u64)0-f->base &&
        f->width && f->height && f->width<=16384 && f->height<=16384 &&
        f->stride>=f->width*4 && (lk_u64)f->stride*f->height<=f->size &&
        f->format>=LK_PIXEL_XRGB8888 && f->format<=LK_PIXEL_ABGR8888;
}
int lk_fb_blit(const struct lk_framebuffer *d,const struct lk_framebuffer *s,
               int sx,int sy,int dx,int dy,int width,int height,int blend)
{
    if(!valid(d) || !valid(s))return -1;
    if(d->base<s->base+s->size && s->base<d->base+d->size)return -1;
    long long x=sx,y=sy,u=dx,v=dy,w=width,h=height;
    if(w<=0 || h<=0)return 0;
    if(x<0){u-=x;w+=x;x=0;}if(y<0){v-=y;h+=y;y=0;}
    if(u<0){x-=u;w+=u;u=0;}if(v<0){y-=v;h+=v;v=0;}
    if(w>(long long)s->width-x)w=(long long)s->width-x;
    if(h>(long long)s->height-y)h=(long long)s->height-y;
    if(w>(long long)d->width-u)w=(long long)d->width-u;
    if(h>(long long)d->height-v)h=(long long)d->height-v;
    if(w<=0 || h<=0)return 0;
    int reverse=(s->format==LK_PIXEL_XBGR8888 || s->format==LK_PIXEL_ABGR8888) !=
                (d->format==LK_PIXEL_XBGR8888 || d->format==LK_PIXEL_ABGR8888);
    int alpha=blend && (s->format==LK_PIXEL_ARGB8888 || s->format==LK_PIXEL_ABGR8888);
    for(long long row=0;row<h;++row){
        const unsigned char *in=(const void *)(lk_uptr)(s->base+(lk_u64)(y+row)*s->stride+(lk_u64)x*4);
        unsigned char *out=(void *)(lk_uptr)(d->base+(lk_u64)(v+row)*d->stride+(lk_u64)u*4);
        if(!reverse && !alpha){memcpy(out,in,(lk_u64)w*4);continue;}
        for(long long col=0;col<w;++col,in+=4,out+=4){
            unsigned a=alpha ? in[3]:255;
            for(unsigned c=0;c<3;++c){
                unsigned value=in[reverse ? 2-c:c]+((unsigned)out[c]*(255-a)+127)/255;
                out[c]=(unsigned char)(value>255 ? 255:value);
            }
            out[3]=255;
        }
    }
    return 1;
}

int lk_fb_blit_scaled(const struct lk_framebuffer *d,const struct lk_framebuffer *s,
                     int sx,int sy,int sw,int sh,int dx,int dy,int dw,int dh,int blend)
{
    if(sw==dw && sh==dh)return lk_fb_blit(d,s,sx,sy,dx,dy,dw,dh,blend);
    if(!valid(d) || !valid(s))return -1;
    if(d->base<s->base+s->size && s->base<d->base+d->size)return -1;
    if(sw<=0 || sh<=0 || dw<=0 || dh<=0)return 0;
    long long left=dx<0 ? 0:dx,top=dy<0 ? 0:dy;
    long long right=(long long)dx+dw,bottom=(long long)dy+dh;
    if(right>d->width)right=d->width;
    if(bottom>d->height)bottom=d->height;
    if(right<=left || bottom<=top)return 0;
    int reverse=(s->format==LK_PIXEL_XBGR8888 || s->format==LK_PIXEL_ABGR8888) !=
                (d->format==LK_PIXEL_XBGR8888 || d->format==LK_PIXEL_ABGR8888);
    int alpha=blend && (s->format==LK_PIXEL_ARGB8888 || s->format==LK_PIXEL_ABGR8888),changed=0;
    int words=!alpha && !((s->base|d->base|s->stride|d->stride)&3);
    long long start=(left-dx)*sw,first=(long long)sx+start/dw,remainder=start%dw;
    long long step=sw/dw,fraction=sw%dw;
    long long last=(long long)sx+(right-1-dx)*sw/dw;
    int opaque_span=words && !reverse && first>=0 && last<s->width;
    for(long long y=top;y<bottom;++y){
        long long iy=(long long)sy+(y-dy)*sh/dh;
        if(iy<0 || iy>=s->height)continue;
        const unsigned char *row=(const void *)(lk_uptr)(s->base+(lk_u64)iy*s->stride);
        unsigned char *out=(void *)(lk_uptr)(d->base+(lk_u64)y*d->stride+(lk_u64)left*4);
        long long ix=first,error=remainder;
        if(opaque_span){
            const lk_u32 *pixels=(const void *)row;
            lk_u32 *target=(void *)out;
            unsigned index=(unsigned)first,carry=(unsigned)remainder;
            unsigned count=(unsigned)(right-left),advance=(unsigned)step;
            unsigned part=(unsigned)fraction,denominator=(unsigned)dw;
            /* The complete source span was checked once. Keep exact nearest
             * neighbour coordinates, without per-pixel bounds/format tests. */
            for(unsigned col=0;col<count;++col){
                target[col]=pixels[index]|0xff000000U;
                index+=advance;carry+=part;
                if(carry>=denominator){++index;carry-=denominator;}
            }
            changed=1;continue;
        }
        for(long long x=left;x<right;++x,out+=4){
            if(ix>=0 && ix<s->width){
                const unsigned char *in=row+ix*4;
                if(words){
                    /* Opaque copies never read the destination. Scanout can
                     * be uncached: even a discarded read is very expensive. */
                    lk_u32 pixel=*(const lk_u32 *)in;
                    if(reverse)pixel=(pixel&0xff00ff00U)|((pixel&255)<<16)|((pixel>>16)&255);
                    *(lk_u32 *)out=pixel|0xff000000U;
                }else{
                    unsigned a=alpha ? in[3]:255;
                    for(unsigned c=0;c<3;++c){
                        unsigned value=in[reverse ? 2-c:c]+(alpha ? ((unsigned)out[c]*(255-a)+127)/255:0);
                        out[c]=(unsigned char)(value>255 ? 255:value);
                    }
                    out[3]=255;
                }
                changed=1;
            }
            ix+=step;error+=fraction;
            if(error>=dw){++ix;error-=dw;}
        }
    }
    return changed;
}

static unsigned xr10_to_8(lk_u32 code)
{
    if(code<=384U)return 0;
    code=(code-384U+1U)/2U;
    return code>255U ? 255U:code;
}
int lk_fb_convert_xr10(const struct lk_framebuffer *d,lk_u64 src,lk_u64 src_size,
                       lk_u32 src_stride,lk_u32 width,lk_u32 height)
{
    if(!valid(d) || !src || !width || !height || width>d->width || height>d->height ||
       (d->format!=LK_PIXEL_XRGB8888 && d->format!=LK_PIXEL_ARGB8888) ||
       src_stride<(lk_u64)width*4 || src_size>~(lk_u64)0-src ||
       (lk_u64)src_stride*(height-1)+(lk_u64)width*4>src_size)return -1;
    if(d->base<src+src_size && src<d->base+d->size)return -1;
    for(lk_u32 y=0;y<height;++y){
        const lk_u32 *in=(const lk_u32 *)(lk_uptr)(src+(lk_u64)y*src_stride);
        lk_u32 *out=(lk_u32 *)(lk_uptr)(d->base+(lk_u64)y*d->stride);
        for(lk_u32 x=0;x<width;++x){
            lk_u32 w=in[x];
            out[x]=0xff000000U|(xr10_to_8((w>>20)&1023U)<<16)|
                   (xr10_to_8((w>>10)&1023U)<<8)|xr10_to_8(w&1023U);
        }
    }
    return 1;
}
