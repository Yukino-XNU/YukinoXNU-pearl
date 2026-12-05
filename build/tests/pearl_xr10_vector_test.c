#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <signal.h>
#include <sys/time.h>
#include <lk/fb_blit.h>
static volatile sig_atomic_t signals;
static void interrupt_test(int sig){
 (void)sig;signals++;
 __asm__ volatile("movi v0.16b,#17\n movi v1.16b,#18\n movi v2.16b,#19\n movi v3.16b,#20\n movi v4.16b,#21\n movi v5.16b,#22\n movi v6.16b,#23\n movi v7.16b,#24" ::: "v0","v1","v2","v3","v4","v5","v6","v7");
 uint64_t flags=0;__asm__ volatile("msr fpsr,%0"::"r"(flags));
}
static unsigned cv(unsigned c){return c<=384?0:c>=894?255:(c-383)/2;}
static uint32_t expected(uint32_t c){return 0xff000000U|(cv((c>>20)&1023)<<16)|(cv((c>>10)&1023)<<8)|cv(c&1023);}
static uint64_t fpsr(){uint64_t r;__asm__ volatile("mrs %0,fpsr":"=r"(r));return r;}
static void setfpsr(uint64_t v){__asm__ volatile("msr fpsr,%0"::"r"(v));}
static void set_canaries(){uint64_t v=UINT64_C(0x1122334455667788);__asm__ volatile("dup v8.2d,%0\n dup v9.2d,%0\n dup v10.2d,%0\n dup v11.2d,%0\n dup v12.2d,%0\n dup v13.2d,%0\n dup v14.2d,%0\n dup v15.2d,%0"::"r"(v):"v8","v9","v10","v11","v12","v13","v14","v15");}
static void check_canaries(){uint64_t v[8];__asm__ volatile("str d8,[%0]\n str d9,[%0,#8]\n str d10,[%0,#16]\n str d11,[%0,#24]\n str d12,[%0,#32]\n str d13,[%0,#40]\n str d14,[%0,#48]\n str d15,[%0,#56]"::"r"(v):"memory");for(unsigned i=0;i<8;i++)assert(v[i]==UINT64_C(0x1122334455667788));}
static void run(unsigned sw,unsigned sh,unsigned pw,unsigned ph,int dx,int dy,int dw,int dh,int exhaustive){
 size_t ss=(sw+5)*4,ds=(pw+5)*4,n=ds*ph;uint32_t *source=malloc(ss*sh);uint8_t *storage=malloc(n+128);assert(source&&storage);memset(storage,0xa5,n+128);
 uint32_t rng=1;
 for(unsigned y=0;y<sh;y++)for(unsigned x=0;x<sw+5;x++){
  rng^=rng<<13;rng^=rng>>17;rng^=rng<<5;
  source[y*(sw+5)+x]=exhaustive?((x&1023)<<20)|((y&1023)<<10)|((x*33+y*17)&1023)|((x&3)<<30):rng;
 }
 struct lk_framebuffer d={(uint64_t)(uintptr_t)(storage+64),n,pw,ph,(uint32_t)ds,LK_PIXEL_XRGB8888};
 setfpsr(UINT64_C(0x0800009f));set_canaries();
 int ret=lk_fb_convert_xr10_scaled(&d,(uint64_t)(uintptr_t)source,ss*sh,(uint32_t)ss,sw,sh,dx,dy,dw,dh);
 assert(ret==1);assert(fpsr()==UINT64_C(0x0800009f));check_canaries();
 for(unsigned y=0;y<ph;y++)for(unsigned x=0;x<pw;x++){
  long long ix=((long long)x-dx)*sw/dw,iy=((long long)y-dy)*sh/dh;
  int inside=(long long)x>=dx&&(long long)x<(long long)dx+dw&&(long long)y>=dy&&(long long)y<(long long)dy+dh&&ix>=0&&ix<sw&&iy>=0&&iy<sh;
  uint32_t want=inside?expected(source[iy*(sw+5)+ix]):0xa5a5a5a5U;
  assert(((uint32_t *)(storage+64+y*ds))[x]==want);
 }
 for(unsigned i=0;i<64;i++)assert(storage[i]==0xa5&&storage[n+64+i]==0xa5);
 for(unsigned y=0;y<ph;y++)for(size_t i=pw*4;i<ds;i++)assert(storage[64+y*ds+i]==0xa5);
 free(storage);free(source);
}
static void bgra_panel(void){
 const unsigned sw=1125,sh=2562,pw=1080,ph=2460,ss=4608,ds=4352;
 uint8_t *source=malloc(ss*sh),*storage=malloc(ds*ph+128);
 assert(source&&storage);
 memset(storage,0xa5,ds*ph+128);
 for(unsigned y=0;y<sh;y++)for(unsigned x=0;x<sw;x++)
  ((uint32_t *)(source+y*ss))[x]=y*0x01072119U+x*0x03050711U;
 struct lk_framebuffer s={(uintptr_t)source,ss*sh,sw,sh,ss,LK_PIXEL_ARGB8888};
 struct lk_framebuffer d={(uintptr_t)(storage+64),ds*ph,pw,ph,ds,LK_PIXEL_XRGB8888};
 setfpsr(UINT64_C(0x0800009f));set_canaries();
 assert(lk_fb_blit_scaled(&d,&s,0,0,sw,sh,0,0,pw,ph,0)==1);
 assert(fpsr()==UINT64_C(0x0800009f));check_canaries();
 for(unsigned y=0;y<ph;y++){
  const uint32_t *in=(const void *)(source+(y*sh/ph)*ss);
  const uint32_t *out=(const void *)(storage+64+y*ds);
  for(unsigned x=0;x<pw;x++)assert(out[x]==(in[x*sw/pw]|0xff000000U));
  for(unsigned x=pw*4;x<ds;x++)assert(storage[64+y*ds+x]==0xa5);
 }
 for(unsigned i=0;i<64;i++)assert(storage[i]==0xa5&&storage[ds*ph+64+i]==0xa5);
 free(storage);free(source);
 puts("BGRA vector PASS: Pearl canvas -> panel, pixels, padding, FPSR and d8-d15");
}
int main(){
 assert(lk_fb_xr10_vector_supported()==1);
 signal(SIGALRM,interrupt_test);struct itimerval timer={{0,500},{0,500}};assert(!setitimer(ITIMER_REAL,&timer,NULL));
 run(1024,1024,1024,1024,0,0,1024,1024,1);
 run(1125,2436,1080,2460,-28,0,1137,2460,0);
 run(1037,49,1080,64,-2,0,1084,64,0);
 run(9,7,21,17,0,0,21,17,0);
 run(32,32,15,15,0,0,15,15,0);
 run(5,5,11,11,2,2,7,7,0);
 for(unsigned w=1;w<34;w++)run(w,9,w,9,0,0,w,9,0);
 bgra_panel();
 timer=(struct itimerval){{0,0},{0,0}};assert(!setitimer(ITIMER_REAL,&timer,NULL));assert(signals>0);
 printf("XR10 vector PASS: >3.7M pixel reference checks, row/alloc guards, clipping and tails, d8-d15/FPSR, %d signal preemptions\n",signals);
}
