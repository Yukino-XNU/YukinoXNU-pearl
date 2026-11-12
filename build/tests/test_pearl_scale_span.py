"""Compare the production scaler with independent per-pixel coordinates."""
from pathlib import Path
import os,subprocess,tempfile,unittest
ROOT=Path(__file__).resolve().parents[2]
class ScaleSpanTests(unittest.TestCase):
 def test_clipped_scaled_pixels_formats_alpha_and_guards(self):
  program=r'''
#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <lk/fb_blit.h>
static unsigned state=91723;
static unsigned random32(void){state=state*1664525U+1013904223U;return state;}
int main(void){unsigned char input[4096],actual[4096],expected[4096];
 for(unsigned test=0;test<3000;++test){unsigned misalign=test%2,swid=1+random32()%24,shgt=1+random32()%24,dwid=1+random32()%24,dhgt=1+random32()%24;
  unsigned sp=swid*4+(test%3)*4+misalign,dp=dwid*4+(test%5)*4+misalign;
  memset(input,0x96,sizeof(input));memset(actual,0x57,sizeof(actual));memcpy(expected,actual,sizeof(actual));
  unsigned char *src=input+32+misalign,*out=actual+32+misalign,*want=expected+32+misalign;
  for(unsigned y=0;y<shgt;++y)for(unsigned x=0;x<swid;++x)for(unsigned c=0;c<4;++c)src[y*sp+x*4+c]=(unsigned char)random32();
  int sx=(int)(random32()%13)-6,sy=(int)(random32()%13)-6,dx=(int)(random32()%31)-15,dy=(int)(random32()%31)-15;
  int sw=1+random32()%35,sh=1+random32()%35,dw=1+random32()%35,dh=1+random32()%35;if(sw==dw&&sh==dh)++dw;
  unsigned sf=1+random32()%4,df=1+random32()%4;int blend=test%2;
  struct lk_framebuffer s={(lk_uptr)src,(lk_u64)sp*shgt,swid,shgt,sp,sf},d={(lk_uptr)out,(lk_u64)dp*dhgt,dwid,dhgt,dp,df};
  int changed=0,reverse=(sf==LK_PIXEL_XBGR8888||sf==LK_PIXEL_ABGR8888)!=(df==LK_PIXEL_XBGR8888||df==LK_PIXEL_ABGR8888);
  int alpha=blend&&(sf==LK_PIXEL_ARGB8888||sf==LK_PIXEL_ABGR8888);
  for(unsigned y=0;y<dhgt;++y)for(unsigned x=0;x<dwid;++x){
   if((int64_t)x<dx||(int64_t)x>=(int64_t)dx+dw||(int64_t)y<dy||(int64_t)y>=(int64_t)dy+dh)continue;
   int64_t ix=sx+((int64_t)x-dx)*sw/dw,iy=sy+((int64_t)y-dy)*sh/dh;if(ix<0||ix>=swid||iy<0||iy>=shgt)continue;
   unsigned char *a=src+iy*sp+ix*4,*b=want+y*dp+x*4;unsigned opacity=alpha?a[3]:255;
   for(unsigned c=0;c<3;++c){unsigned v=a[reverse?2-c:c]+(alpha?(b[c]*(255-opacity)+127)/255:0);b[c]=(unsigned char)(v>255?255:v);}b[3]=255;changed=1;
  }
  assert(lk_fb_blit_scaled(&d,&s,sx,sy,sw,sh,dx,dy,dw,dh,blend)==changed);
  assert(!memcmp(actual,expected,sizeof(actual)));
 }
 puts("PASS:3000 independent scaled/clipped rectangles,4formats,alpha,unaligned paths,and complete padding/guards");
}
'''
  with tempfile.TemporaryDirectory() as d:
   p=Path(d);(p/'test.c').write_text(program)
   subprocess.run([os.environ.get('HOST_CC','cc'),'-std=c11','-O2','-Wall','-Wextra','-Werror','-fsanitize=address,undefined','-I'+str(ROOT/'application/include'),str(p/'test.c'),str(ROOT/'application/simplefb/blit.c'),'-o',str(p/'test')],check=True)
   subprocess.run([str(p/'test')],check=True,timeout=30)
if __name__=='__main__':unittest.main()
