#include <lk/fb_blit.h>
#include <lk/memory.h>

static int valid(const struct lk_framebuffer *f)
{
    return f && f->base && f->size && f->size<=~(lk_u64)0-f->base &&
        f->width && f->height && f->width<=16384 && f->height<=16384 &&
        f->stride>=f->width*4 && (lk_u64)f->stride*f->height<=f->size &&
        f->format>=LK_PIXEL_XRGB8888 && f->format<=LK_PIXEL_ABGR8888;
}
static inline lk_u32 blend_premul_bgra(lk_u32 base, lk_u32 over)
{
    unsigned a = over >> 24;
    if (a == 0xffU)
        return over;
    unsigned inv = 255U - a;
    unsigned b = (over & 0xffU) + ((((base & 0xffU) * inv + 128U) * 257U) >> 16);
    unsigned g = ((over >> 8) & 0xffU) + (((((base >> 8) & 0xffU) * inv + 128U) * 257U) >> 16);
    unsigned r = ((over >> 16) & 0xffU) + (((((base >> 16) & 0xffU) * inv + 128U) * 257U) >> 16);
    if (b > 255U) b = 255U;
    if (g > 255U) g = 255U;
    if (r > 255U) r = 255U;
    return 0xff000000U | (r << 16) | (g << 8) | b;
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
    int aligned=!((s->base|d->base|s->stride|d->stride)&3);
    for(long long row=0;row<h;++row){
        const unsigned char *in=(const void *)(lk_uptr)(s->base+(lk_u64)(y+row)*s->stride+(lk_u64)x*4);
        unsigned char *out=(void *)(lk_uptr)(d->base+(lk_u64)(v+row)*d->stride+(lk_u64)u*4);
        if(!reverse && !alpha){memcpy(out,in,(lk_u64)w*4);continue;}
        if(!reverse && aligned){
            const lk_u32 *sp=(const lk_u32 *)(const void *)in;
            lk_u32 *dp=(lk_u32 *)(void *)out;
            for(long long col=0;col<w;++col){
                lk_u32 ov=sp[col];
                if(ov==0){dp[col]|=0xff000000U;continue;}
                if((ov>>24)==0xffU){dp[col]=ov;continue;}
                dp[col]=blend_premul_bgra(dp[col],ov);
            }
            continue;
        }
        for(long long col=0;col<w;++col,in+=4,out+=4){
            if(alpha && !in[0] && !in[1] && !in[2] && !in[3]){out[3]=255;continue;}
            unsigned a=alpha ? in[3]:255;
            if(a==255){
                out[0]=in[reverse ? 2:0];
                out[1]=in[1];
                out[2]=in[reverse ? 0:2];
                out[3]=255;
                continue;
            }
            unsigned inv=255U-a;
            for(unsigned c=0;c<3;++c){
                unsigned value=in[reverse ? 2-c:c]+((((unsigned)out[c]*inv+128U)*257U)>>16);
                out[c]=(unsigned char)(value>255 ? 255:value);
            }
            out[3]=255;
        }
    }
    return 1;
}

struct opaque_run {
    unsigned source;
    unsigned length;
};

/* Near-unity scaling typically repeats or skips just a few columns. Build
 * their boundaries once, then use consecutive source pixels on every row. */
static unsigned build_opaque_runs(struct opaque_run *runs, unsigned capacity,
                                  unsigned columns, unsigned source, unsigned carry,
                                  unsigned step, unsigned fraction, unsigned denominator)
{
    unsigned count = 1;
    runs[0] = (struct opaque_run){source, 1};
    for (unsigned x = 1; x < columns; ++x) {
        unsigned next = source + step;
        carry += fraction;
        if (carry >= denominator) {
            ++next;
            carry -= denominator;
        }
        if (next == source + 1) {
            ++runs[count - 1].length;
        } else {
            if (count == capacity)
                return 0;
            runs[count++] = (struct opaque_run){next, 1};
        }
        source = next;
    }
    return count;
}

static void copy_opaque_run(lk_u32 *target, const lk_u32 *source, unsigned length)
{
#if defined(__aarch64__) && defined(LK_XR10_NEON)
    /* The native framebuffer workloop can use caller-saved SIMD registers.
     * Bitwise operations leave FP status untouched. Use 64B/32B paired
     * load/stores to fill Write-Combine scanout lines cleanly. */
    if (length >= 4) {
        unsigned rem = length;
        __asm__ volatile(
            "movi v4.4s, #255, lsl #24\n"
            "cmp %w[rem], #16\n"
            "b.lo 2f\n"
            "1:\n"
            "ldp q0, q1, [%[source]], #32\n"
            "ldp q2, q3, [%[source]], #32\n"
            "orr v0.16b, v0.16b, v4.16b\n"
            "orr v1.16b, v1.16b, v4.16b\n"
            "orr v2.16b, v2.16b, v4.16b\n"
            "orr v3.16b, v3.16b, v4.16b\n"
            "stp q0, q1, [%[target]], #32\n"
            "stp q2, q3, [%[target]], #32\n"
            "sub %w[rem], %w[rem], #16\n"
            "cmp %w[rem], #16\n"
            "b.hs 1b\n"
            "2:\n"
            "cmp %w[rem], #8\n"
            "b.lo 3f\n"
            "ldp q0, q1, [%[source]], #32\n"
            "orr v0.16b, v0.16b, v4.16b\n"
            "orr v1.16b, v1.16b, v4.16b\n"
            "stp q0, q1, [%[target]], #32\n"
            "sub %w[rem], %w[rem], #8\n"
            "3:\n"
            "cmp %w[rem], #4\n"
            "b.lo 4f\n"
            "ldr q0, [%[source]], #16\n"
            "orr v0.16b, v0.16b, v4.16b\n"
            "str q0, [%[target]], #16\n"
            "sub %w[rem], %w[rem], #4\n"
            "4:\n"
            : [source] "+&r"(source), [target] "+&r"(target), [rem] "+&r"(rem)
            : : "v0", "v1", "v2", "v3", "v4", "cc", "memory");
        length = rem;
    }
#else
    /* Independent adjacent words let the integer-only kernel use paired
     * loads and stores. Each pixel still gets the expected opaque alpha. */
    while (length >= 4) {
        target[0] = source[0] | 0xff000000U;
        target[1] = source[1] | 0xff000000U;
        target[2] = source[2] | 0xff000000U;
        target[3] = source[3] | 0xff000000U;
        source += 4;
        target += 4;
        length -= 4;
    }
#endif
    for (unsigned x = 0; x < length; ++x)
        target[x] = source[x] | 0xff000000U;
}

int lk_fb_blit_scaled_rows(const struct lk_framebuffer *d,const struct lk_framebuffer *s,
                           int sx,int sy,int sw,int sh,int dx,int dy,int dw,int dh,int blend,
                           int y_begin,int y_end)
{
    if(!valid(d) || !valid(s))return -1;
    if(d->base<s->base+s->size && s->base<d->base+d->size)return -1;
    if(sw<=0 || sh<=0 || dw<=0 || dh<=0)return 0;
    long long left=dx<0 ? 0:dx,top=dy<0 ? 0:dy;
    long long right=(long long)dx+dw,bottom=(long long)dy+dh;
    if(right>d->width)right=d->width;
    if(bottom>d->height)bottom=d->height;
    if(y_begin>top)top=y_begin;
    if(y_end<bottom)bottom=y_end;
    if(right<=left || bottom<=top)return 0;
    if(sw==dw && sh==dh)
        return lk_fb_blit(d,s,sx,sy+(int)(top-dy),dx,(int)top,dw,(int)(bottom-top),blend);
    int reverse=(s->format==LK_PIXEL_XBGR8888 || s->format==LK_PIXEL_ABGR8888) !=
                (d->format==LK_PIXEL_XBGR8888 || d->format==LK_PIXEL_ABGR8888);
    int alpha=blend && (s->format==LK_PIXEL_ARGB8888 || s->format==LK_PIXEL_ABGR8888),changed=0;
    int words=!alpha && !((s->base|d->base|s->stride|d->stride)&3);
    long long start=(left-dx)*sw,first=(long long)sx+start/dw,remainder=start%dw;
    long long step=sw/dw,fraction=sw%dw;
    long long last=(long long)sx+(right-1-dx)*sw/dw;
    int opaque_span=words && !reverse && first>=0 && last<s->width;
    struct opaque_run runs[64];
    unsigned run_count = 0;
    if (opaque_span && step <= 1)
        run_count = build_opaque_runs(runs, sizeof(runs) / sizeof(runs[0]),
                                      (unsigned)(right - left), (unsigned)first,
                                      (unsigned)remainder, (unsigned)step,
                                      (unsigned)fraction, (unsigned)dw);
    for(long long y=top;y<bottom;++y){
        long long iy=(long long)sy+(y-dy)*sh/dh;
        if(iy<0 || iy>=s->height)continue;
        const unsigned char *row=(const void *)(lk_uptr)(s->base+(lk_u64)iy*s->stride);
        unsigned char *out=(void *)(lk_uptr)(d->base+(lk_u64)y*d->stride+(lk_u64)left*4);
        long long ix=first,error=remainder;
        if(opaque_span){
            const lk_u32 *pixels=(const void *)row;
            lk_u32 *target=(void *)out;
            if (run_count) {
                for (unsigned r = 0; r < run_count; ++r) {
                    copy_opaque_run(target, pixels + runs[r].source, runs[r].length);
                    target += runs[r].length;
                }
                changed = 1;
                continue;
            }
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
                    if(alpha && !in[0] && !in[1] && !in[2] && !in[3]){
                        out[3]=255;
                    }else{
                        unsigned a=alpha ? in[3]:255;
                        if(a==255){
                            out[0]=in[reverse ? 2:0];
                            out[1]=in[1];
                            out[2]=in[reverse ? 0:2];
                            out[3]=255;
                        }else{
                            unsigned inv=255U-a;
                            for(unsigned c=0;c<3;++c){
                                unsigned value=in[reverse ? 2-c:c]+((((unsigned)out[c]*inv+128U)*257U)>>16);
                                out[c]=(unsigned char)(value>255 ? 255:value);
                            }
                            out[3]=255;
                        }
                    }
                }
                changed=1;
            }
            ix+=step;error+=fraction;
            if(error>=dw){++ix;error-=dw;}
        }
    }
    return changed;
}

static void composite2_run(lk_u32 *target, const lk_u32 *s0, const lk_u32 *s1, unsigned length)
{
#if defined(__aarch64__) && defined(LK_XR10_NEON)
    while (length >= 4) {
        lk_u64 w0, w1;
        memcpy(&w0, s1, 8);
        memcpy(&w1, s1 + 2, 8);
        if ((w0 | w1) == 0ULL) {
            unsigned pixels = 4;
            const lk_u32 *scan = s1 + 4;
            unsigned rem = length - 4;
            while (rem >= 4) {
                lk_u64 q0, q1;
                memcpy(&q0, scan, 8);
                memcpy(&q1, scan + 2, 8);
                if ((q0 | q1) != 0ULL)
                    break;
                pixels += 4;
                scan += 4;
                rem -= 4;
            }
            copy_opaque_run(target, s0, pixels);
            target += pixels;
            s0 += pixels;
            s1 += pixels;
            length -= pixels;
            continue;
        }
        lk_u32 a0 = (lk_u32)w0, a1 = (lk_u32)(w0 >> 32);
        lk_u32 a2 = (lk_u32)w1, a3 = (lk_u32)(w1 >> 32);
        if ((a0 & a1 & a2 & a3) >= 0xff000000U) {
            __asm__ volatile(
                "ldr q0, [%[s1]], #16\n"
                "str q0, [%[dst]], #16\n"
                : [s1] "+&r"(s1), [dst] "+&r"(target)
                : : "v0", "memory");
            s0 += 4;
            length -= 4;
            continue;
        }
        lk_u32 tmp[4];
        tmp[0] = (a0 == 0U) ? (s0[0] | 0xff000000U)
               : (a0 >= 0xff000000U) ? a0 : blend_premul_bgra(s0[0], a0);
        tmp[1] = (a1 == 0U) ? (s0[1] | 0xff000000U)
               : (a1 >= 0xff000000U) ? a1 : blend_premul_bgra(s0[1], a1);
        tmp[2] = (a2 == 0U) ? (s0[2] | 0xff000000U)
               : (a2 >= 0xff000000U) ? a2 : blend_premul_bgra(s0[2], a2);
        tmp[3] = (a3 == 0U) ? (s0[3] | 0xff000000U)
               : (a3 >= 0xff000000U) ? a3 : blend_premul_bgra(s0[3], a3);
        const lk_u32 *tp = tmp;
        __asm__ volatile(
            "ldr q0, [%[tp]]\n"
            "str q0, [%[dst]], #16\n"
            : [dst] "+&r"(target)
            : [tp] "r"(tp)
            : "v0", "memory");
        s0 += 4;
        s1 += 4;
        length -= 4;
    }
#endif
    while (length >= 2) {
        lk_u32 o0 = s1[0], o1 = s1[1];
        if ((o0 | o1) == 0U) {
            target[0] = s0[0] | 0xff000000U;
            target[1] = s0[1] | 0xff000000U;
        } else {
            target[0] = (o0 == 0U) ? (s0[0] | 0xff000000U)
                      : (o0 >= 0xff000000U) ? o0
                      : blend_premul_bgra(s0[0], o0);
            target[1] = (o1 == 0U) ? (s0[1] | 0xff000000U)
                      : (o1 >= 0xff000000U) ? o1
                      : blend_premul_bgra(s0[1], o1);
        }
        s0 += 2;
        s1 += 2;
        target += 2;
        length -= 2;
    }
    if (length) {
        lk_u32 o0 = s1[0];
        target[0] = (o0 == 0U) ? (s0[0] | 0xff000000U)
                  : (o0 >= 0xff000000U) ? o0
                  : blend_premul_bgra(s0[0], o0);
    }
}

int lk_fb_blit_composite_rows(const struct lk_framebuffer *d,
                              const struct lk_framebuffer *layers, unsigned layer_count,
                              int dx, int dy, int dw, int dh,
                              int y_begin, int y_end)
{
    if (!valid(d) || !layers || layer_count < 2 || layer_count > 4)
        return -1;
    if (d->format != LK_PIXEL_XRGB8888 && d->format != LK_PIXEL_ARGB8888)
        return -1;
    if ((d->base | d->stride) & 3)
        return -1;
    lk_u32 sw = layers[0].width, sh = layers[0].height;
    for (unsigned i = 0; i < layer_count; ++i) {
        if (!valid(&layers[i]) || layers[i].width != sw || layers[i].height != sh ||
            layers[i].format != LK_PIXEL_ARGB8888 ||
            ((layers[i].base | layers[i].stride) & 3))
            return -1;
        if (d->base < layers[i].base + layers[i].size &&
            layers[i].base < d->base + d->size)
            return -1;
    }
    if (dw <= 0 || dh <= 0)
        return 0;
    long long left = dx < 0 ? 0 : dx, top = dy < 0 ? 0 : dy;
    long long right = (long long)dx + dw, bottom = (long long)dy + dh;
    if (right > d->width) right = d->width;
    if (bottom > d->height) bottom = d->height;
    if (y_begin > top) top = y_begin;
    if (y_end < bottom) bottom = y_end;
    if (right <= left || bottom <= top)
        return 0;

    long long start = (left - dx) * (long long)sw;
    long long first = start / dw, remainder = start % dw;
    long long step = (long long)sw / dw, fraction = (long long)sw % dw;
    long long last = (right - 1 - dx) * (long long)sw / dw;
    if (first < 0 || last >= (long long)sw)
        return -1;

    struct opaque_run runs[64];
    unsigned run_count = 0;
    if (step <= 1)
        run_count = build_opaque_runs(runs, sizeof(runs) / sizeof(runs[0]),
                                      (unsigned)(right - left), (unsigned)first,
                                      (unsigned)remainder, (unsigned)step,
                                      (unsigned)fraction, (unsigned)dw);

    const lk_u32 *row_ptrs[4];
    for (long long y = top; y < bottom; ++y) {
        long long iy = (y - dy) * (long long)sh / dh;
        if (iy < 0 || iy >= (long long)sh)
            continue;
        for (unsigned i = 0; i < layer_count; ++i)
            row_ptrs[i] = (const lk_u32 *)(const void *)(lk_uptr)(
                layers[i].base + (lk_u64)iy * layers[i].stride);
        lk_u32 *target = (lk_u32 *)(void *)(lk_uptr)(
            d->base + (lk_u64)y * d->stride + (lk_u64)left * 4);

        if (layer_count == 2 && run_count) {
            const lk_u32 *r0 = row_ptrs[0];
            const lk_u32 *r1 = row_ptrs[1];
            for (unsigned r = 0; r < run_count; ++r) {
                composite2_run(target, r0 + runs[r].source, r1 + runs[r].source, runs[r].length);
                target += runs[r].length;
            }
            continue;
        }

        unsigned index = (unsigned)first, carry = (unsigned)remainder;
        unsigned count = (unsigned)(right - left), advance = (unsigned)step;
        unsigned part = (unsigned)fraction, denominator = (unsigned)dw;
        for (unsigned col = 0; col < count; ++col) {
            lk_u32 acc = row_ptrs[0][index] | 0xff000000U;
            for (unsigned i = 1; i < layer_count; ++i) {
                lk_u32 ov = row_ptrs[i][index];
                if (ov == 0) continue;
                acc = ((ov >> 24) == 0xffU) ? ov : blend_premul_bgra(acc, ov);
            }
            target[col] = acc;
            index += advance;
            carry += part;
            if (carry >= denominator) {
                ++index;
                carry -= denominator;
            }
        }
    }
    return 1;
}

int lk_fb_blit_scaled(const struct lk_framebuffer *d,const struct lk_framebuffer *s,
                     int sx,int sy,int sw,int sh,int dx,int dy,int dw,int dh,int blend)
{
    if(!d)return -1;
    return lk_fb_blit_scaled_rows(d,s,sx,sy,sw,sh,dx,dy,dw,dh,blend,0,(int)d->height);
}

static unsigned xr10_to_8(lk_u32 code)
{
    if(code<=384U)return 0;
    code=(code-384U+1U)/2U;
    return code>255U ? 255U:code;
}

/* 10-bit code -> 8-bit is a pure function of the code, and a whole frame
 * touches every channel of 2.7M pixels: build the 1 KiB table once instead of
 * running the clamp/rounding arithmetic three times per pixel. */
static unsigned char xr10_table[1024];
static int xr10_table_ready;

/* This leaf runs on a normal XNU thread after the native exception entry has
 * saved SIMD state. Only caller-saved q0-q7 are used; FPSR is restored and
 * FPCR/CPACR are untouched. Loader and other profiles retain the scalar path. */
int lk_fb_xr10_vector_supported(void)
{
#if defined(__aarch64__) && defined(LK_XR10_NEON)
    return 1;
#else
    return 0;
#endif
}

#if defined(__aarch64__) && defined(LK_XR10_NEON)
static void xr10_vector_span(lk_u32 *out,const lk_u32 *in,lk_u32 blocks)
{
    lk_u64 bias=384,mask=1023;
    __asm__ volatile(
        "dup v4.4s, %w[bias]\n"
        "dup v5.4s, %w[mask]\n"
        "movi v6.4s, #0\n"
        "movi v7.4s, #255\n"
        "movi v16.4s, #255, lsl #24\n"
        "cmp %w[blocks], #2\n"
        "b.lo 2f\n"
        "1:\n"
        "ldp q0, q17, [%[in]], #32\n"
        "ushr v1.4s, v0.4s, #20\n"
        "ushr v18.4s, v17.4s, #20\n"
        "ushr v2.4s, v0.4s, #10\n"
        "ushr v19.4s, v17.4s, #10\n"
        "and v1.16b, v1.16b, v5.16b\n"
        "and v18.16b, v18.16b, v5.16b\n"
        "and v2.16b, v2.16b, v5.16b\n"
        "and v19.16b, v19.16b, v5.16b\n"
        "and v3.16b, v0.16b, v5.16b\n"
        "and v20.16b, v17.16b, v5.16b\n"
        "sub v1.4s, v1.4s, v4.4s\n"
        "sub v18.4s, v18.4s, v4.4s\n"
        "sub v2.4s, v2.4s, v4.4s\n"
        "sub v19.4s, v19.4s, v4.4s\n"
        "sub v3.4s, v3.4s, v4.4s\n"
        "sub v20.4s, v20.4s, v4.4s\n"
        "smax v1.4s, v1.4s, v6.4s\n"
        "smax v18.4s, v18.4s, v6.4s\n"
        "smax v2.4s, v2.4s, v6.4s\n"
        "smax v19.4s, v19.4s, v6.4s\n"
        "smax v3.4s, v3.4s, v6.4s\n"
        "smax v20.4s, v20.4s, v6.4s\n"
        "urshr v1.4s, v1.4s, #1\n"
        "urshr v18.4s, v18.4s, #1\n"
        "urshr v2.4s, v2.4s, #1\n"
        "urshr v19.4s, v19.4s, #1\n"
        "urshr v3.4s, v3.4s, #1\n"
        "urshr v20.4s, v20.4s, #1\n"
        "umin v1.4s, v1.4s, v7.4s\n"
        "umin v18.4s, v18.4s, v7.4s\n"
        "umin v2.4s, v2.4s, v7.4s\n"
        "umin v19.4s, v19.4s, v7.4s\n"
        "umin v3.4s, v3.4s, v7.4s\n"
        "umin v20.4s, v20.4s, v7.4s\n"
        "shl v1.4s, v1.4s, #16\n"
        "shl v18.4s, v18.4s, #16\n"
        "shl v2.4s, v2.4s, #8\n"
        "shl v19.4s, v19.4s, #8\n"
        "orr v1.16b, v1.16b, v2.16b\n"
        "orr v18.16b, v18.16b, v19.16b\n"
        "orr v1.16b, v1.16b, v3.16b\n"
        "orr v18.16b, v18.16b, v20.16b\n"
        "orr v1.16b, v1.16b, v16.16b\n"
        "orr v18.16b, v18.16b, v16.16b\n"
        "stp q1, q18, [%[out]], #32\n"
        "sub %w[blocks], %w[blocks], #2\n"
        "cmp %w[blocks], #2\n"
        "b.hs 1b\n"
        "2:\n"
        "cbz %w[blocks], 3f\n"
        "ldr q0, [%[in]], #16\n"
        "ushr v1.4s, v0.4s, #20\n"
        "ushr v2.4s, v0.4s, #10\n"
        "and v1.16b, v1.16b, v5.16b\n"
        "and v2.16b, v2.16b, v5.16b\n"
        "and v3.16b, v0.16b, v5.16b\n"
        "sub v1.4s, v1.4s, v4.4s\n"
        "sub v2.4s, v2.4s, v4.4s\n"
        "sub v3.4s, v3.4s, v4.4s\n"
        "smax v1.4s, v1.4s, v6.4s\n"
        "smax v2.4s, v2.4s, v6.4s\n"
        "smax v3.4s, v3.4s, v6.4s\n"
        "urshr v1.4s, v1.4s, #1\n"
        "urshr v2.4s, v2.4s, #1\n"
        "urshr v3.4s, v3.4s, #1\n"
        "umin v1.4s, v1.4s, v7.4s\n"
        "umin v2.4s, v2.4s, v7.4s\n"
        "umin v3.4s, v3.4s, v7.4s\n"
        "shl v1.4s, v1.4s, #16\n"
        "shl v2.4s, v2.4s, #8\n"
        "orr v1.16b, v1.16b, v2.16b\n"
        "orr v1.16b, v1.16b, v3.16b\n"
        "orr v1.16b, v1.16b, v16.16b\n"
        "str q1, [%[out]], #16\n"
        "3:\n"
        : [in] "+r"(in), [out] "+r"(out), [blocks] "+r"(blocks)
        : [bias] "r"(bias), [mask] "r"(mask)
        : "v0","v1","v2","v3","v4","v5","v6","v7",
          "v16","v17","v18","v19","v20","cc","memory");
}
#endif

static const unsigned char *xr10_lookup(void)
{
    if(!xr10_table_ready){
        for(unsigned i=0;i<1024;++i)xr10_table[i]=(unsigned char)xr10_to_8(i);
        xr10_table_ready=1;
    }
    return xr10_table;
}

int lk_fb_convert_xr10(const struct lk_framebuffer *d,lk_u64 src,lk_u64 src_size,
                       lk_u32 src_stride,lk_u32 width,lk_u32 height)
{
    if(!valid(d) || !src || !width || !height || width>d->width || height>d->height ||
       (d->format!=LK_PIXEL_XRGB8888 && d->format!=LK_PIXEL_ARGB8888) ||
       src_stride<(lk_u64)width*4 || src_size>~(lk_u64)0-src ||
       (lk_u64)src_stride*(height-1)+(lk_u64)width*4>src_size)return -1;
    if(d->base<src+src_size && src<d->base+d->size)return -1;
    const unsigned char *lut=xr10_lookup();
    for(lk_u32 y=0;y<height;++y){
        const lk_u32 *in=(const lk_u32 *)(lk_uptr)(src+(lk_u64)y*src_stride);
        lk_u32 *out=(lk_u32 *)(lk_uptr)(d->base+(lk_u64)y*d->stride);
        for(lk_u32 x=0;x<width;++x){
            lk_u32 w=in[x];
            out[x]=0xff000000U|((lk_u32)lut[(w>>20)&1023U]<<16)|
                   ((lk_u32)lut[(w>>10)&1023U]<<8)|(lk_u32)lut[w&1023U];
        }
    }
    return 1;
}

/* Whole-panel aspect-fill geometry does not change between frames, and every
 * destination pixel then maps inside the source. Cache the source index for
 * each column/row so the hot loop has no per-pixel coordinate math or bounds
 * test. A letterboxed or oversized viewport falls back to the checked loop. */
#define XR10_MAP_MAX 4096
static lk_u32 xr10_xmap[XR10_MAP_MAX];
static lk_u32 xr10_ymap[XR10_MAP_MAX];
static int xr10_map_dx,xr10_map_dy,xr10_map_dw,xr10_map_dh,xr10_map_valid;
static lk_u32 xr10_map_sw,xr10_map_sh,xr10_map_width,xr10_map_height;
#if defined(__aarch64__) && defined(LK_XR10_NEON)
static struct { lk_u32 first,source,count; } xr10_runs[XR10_MAP_MAX];
static lk_u32 xr10_run_count;
#endif

static int
xr10_build_maps(lk_u32 sw,lk_u32 sh,int dx,int dy,int dw,int dh,
                lk_u32 width,lk_u32 height)
{
    if(width>XR10_MAP_MAX || height>XR10_MAP_MAX)return 0;
    if(xr10_map_valid && xr10_map_dx==dx && xr10_map_dy==dy &&
       xr10_map_dw==dw && xr10_map_dh==dh && xr10_map_sw==sw &&
       xr10_map_sh==sh && xr10_map_width==width && xr10_map_height==height)
        return 1;
    xr10_map_valid=0;
    for(lk_u32 x=0;x<width;++x){
        long long ix=((long long)x-dx)*sw/dw;
        if(ix<0 || ix>=(long long)sw)return 0;
        xr10_xmap[x]=(lk_u32)ix;
    }
    for(lk_u32 y=0;y<height;++y){
        long long iy=((long long)y-dy)*sh/dh;
        if(iy<0 || iy>=(long long)sh)return 0;
        xr10_ymap[y]=(lk_u32)iy;
    }
#if defined(__aarch64__) && defined(LK_XR10_NEON)
    xr10_run_count=0;
    for(lk_u32 first=0;first<width;){
        lk_u32 end=first+1;
        while(end<width && xr10_xmap[end]==xr10_xmap[end-1]+1)++end;
        xr10_runs[xr10_run_count].first=first;
        xr10_runs[xr10_run_count].source=xr10_xmap[first];
        xr10_runs[xr10_run_count++].count=end-first;
        first=end;
    }
#endif
    xr10_map_dx=dx;xr10_map_dy=dy;xr10_map_dw=dw;xr10_map_dh=dh;
    xr10_map_sw=sw;xr10_map_sh=sh;xr10_map_width=width;xr10_map_height=height;
    xr10_map_valid=1;
    return 1;
}

void lk_fb_xr10_prepare_maps(lk_u32 sw,lk_u32 sh,int dx,int dy,int dw,int dh,
                             lk_u32 width,lk_u32 height)
{
    (void)xr10_lookup();
    if(sw && sh && dw>0 && dh>0)
        (void)xr10_build_maps(sw,sh,dx,dy,dw,dh,width,height);
}

int lk_fb_convert_xr10_scaled_rows(const struct lk_framebuffer *d,lk_u64 src,lk_u64 src_size,
                                   lk_u32 src_stride,lk_u32 sw,lk_u32 sh,
                                   int dx,int dy,int dw,int dh,int y_begin,int y_end)
{
    if(!valid(d) || !src || !sw || !sh || sw>16384 || sh>16384 ||
       (d->format!=LK_PIXEL_XRGB8888 && d->format!=LK_PIXEL_ARGB8888) ||
       src_stride<(lk_u64)sw*4 || src_size>~(lk_u64)0-src ||
       (lk_u64)src_stride*(sh-1)+(lk_u64)sw*4>src_size || dw<=0 || dh<=0)return -1;
    if(d->base<src+src_size && src<d->base+d->size)return -1;
    long long left=dx<0 ? 0:dx,top=dy<0 ? 0:dy;
    long long right=(long long)dx+dw,bottom=(long long)dy+dh;
    if(right>d->width)right=d->width;
    if(bottom>d->height)bottom=d->height;
    int full_frame=(left==0 && top==0 && right==(long long)d->width && bottom==(long long)d->height);
    if(y_begin>top)top=y_begin;
    if(y_end<bottom)bottom=y_end;
    if(right<=left || bottom<=top)return 0;
    const unsigned char *lut=xr10_lookup();
    if(full_frame && xr10_map_valid && xr10_map_dx==dx && xr10_map_dy==dy &&
       xr10_map_dw==dw && xr10_map_dh==dh && xr10_map_sw==sw && xr10_map_sh==sh &&
       xr10_map_width==d->width && xr10_map_height==d->height){
#if defined(__aarch64__) && defined(LK_XR10_NEON)
        lk_u64 saved_fpsr=0;
        int use_vector=(xr10_run_count<=d->width/4);
        if(use_vector)__asm__ volatile("mrs %0, fpsr":"=r"(saved_fpsr));
#endif
        for(lk_u32 y=(lk_u32)top;y<(lk_u32)bottom;++y){
            const lk_u32 *in=(const void *)(lk_uptr)(src+(lk_u64)xr10_ymap[y]*src_stride);
            lk_u32 *out=(void *)(lk_uptr)(d->base+(lk_u64)y*d->stride);
#if defined(__aarch64__) && defined(LK_XR10_NEON)
            /* Upscale/crop consists mostly of long contiguous spans. Small
             * spans and irregular downscales keep the original scalar path. */
            if(use_vector){
                for(lk_u32 run=0;run<xr10_run_count;++run){
                    lk_u32 first=xr10_runs[run].first;
                    lk_u32 source=xr10_runs[run].source;
                    lk_u32 count=xr10_runs[run].count;
                    lk_u32 vector=count&~3U;
                    if(vector)xr10_vector_span(out+first,in+source,vector/4);
                    for(lk_u32 i=vector;i<count;++i){
                        lk_u32 w=in[source+i];
                        out[first+i]=0xff000000U|((lk_u32)lut[(w>>20)&1023U]<<16)|
                            ((lk_u32)lut[(w>>10)&1023U]<<8)|(lk_u32)lut[w&1023U];
                    }
                }
                continue;
            }
#endif
            for(lk_u32 x=0;x<d->width;++x){
                lk_u32 w=in[xr10_xmap[x]];
                out[x]=0xff000000U|((lk_u32)lut[(w>>20)&1023U]<<16)|
                       ((lk_u32)lut[(w>>10)&1023U]<<8)|(lk_u32)lut[w&1023U];
            }
        }
#if defined(__aarch64__) && defined(LK_XR10_NEON)
        if(use_vector)__asm__ volatile("msr fpsr, %0"::"r"(saved_fpsr));
#endif
        return 1;
    }
    long long step=sw/dw,fraction=sw%dw,changed=0;
    for(long long y=top;y<bottom;++y){
        long long iy=((long long)y-dy)*sh/dh;
        if(iy<0 || iy>=sh)continue;
        const lk_u32 *in=(const void *)(lk_uptr)(src+(lk_u64)iy*src_stride);
        lk_u32 *out=(void *)(lk_uptr)(d->base+(lk_u64)y*d->stride);
        long long start=((long long)left-dx)*sw;
        long long ix=start/dw,error=start%dw;
        for(long long x=left;x<right;++x){
            if(ix>=0 && ix<sw){
                lk_u32 w=in[ix];
                out[x]=0xff000000U|((lk_u32)lut[(w>>20)&1023U]<<16)|
                       ((lk_u32)lut[(w>>10)&1023U]<<8)|(lk_u32)lut[w&1023U];
                changed=1;
            }
            ix+=step;error+=fraction;
            if(error>=dw){++ix;error-=dw;}
        }
    }
    return (int)changed;
}

int lk_fb_convert_xr10_scaled(const struct lk_framebuffer *d,lk_u64 src,lk_u64 src_size,
                              lk_u32 src_stride,lk_u32 sw,lk_u32 sh,
                              int dx,int dy,int dw,int dh)
{
    if(!d)return -1;
    lk_fb_xr10_prepare_maps(sw,sh,dx,dy,dw,dh,d->width,d->height);
    return lk_fb_convert_xr10_scaled_rows(d,src,src_size,src_stride,sw,sh,dx,dy,dw,dh,0,(int)d->height);
}
