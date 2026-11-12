"""Check20-second scheduling and the prepared full-pixel reference."""
from pathlib import Path
import os,subprocess,tempfile,unittest
ROOT=Path(__file__).resolve().parents[2]
class TimingTests(unittest.TestCase):
 def test_duration_deadlines_aspect_and_reference_equivalence(self):
  source=r'''
#include <assert.h>
#include <stdio.h>
#include "frame-timing.h"
#include "pyramid-math.h"
int main(void){
 assert(PEARL_GPU_DURATION_NS==20000000000ULL);
 assert(pearl_gpu_frame_sleep_ns(100,100,1)==33333333);
 assert(pearl_gpu_frame_sleep_ns(100,10000000+100,1)==23333333);
 assert(!pearl_gpu_frame_sleep_ns(100,50000000+100,1));
 assert(!pearl_gpu_frame_sleep_ns(100,PEARL_GPU_DURATION_NS+100,600));
 assert(pearl_gpu_frame_sleep_ns(100,PEARL_GPU_DURATION_NS-1+100,600)==1);
 assert(fabsf(pearl_gpu_rotation_angle(750000000)-1.57079632679f)<0.00001f);
 assert(pearl_gpu_rotation_angle(0)==pearl_gpu_rotation_angle(3000000000ULL));
 unsigned comparisons=0;
 for(unsigned frame=0;frame<94;++frame){
  unsigned width=frame<90?128:1080,height=frame<90?128:820;
  float matrix[16],points[4][3];pearl_pyramid_matrix((float)frame*0.173f,matrix);
  float original[16];for(unsigned i=0;i<16;++i)original[i]=matrix[i];
  pearl_pyramid_aspect(matrix,width,height);
  for(unsigned c=0;c<4;++c){assert(matrix[c*4]==original[c*4]*((float)height/width));for(unsigned r=1;r<4;++r)assert(matrix[c*4+r]==original[c*4+r]);}
  pearl_pyramid_project(matrix,points,width,height);struct pearl_pyramid_reference ref;pearl_pyramid_prepare_reference(&ref,points);
  for(unsigned y=0;y<height;++y)for(unsigned x=0;x<width;++x){
   uint32_t old=0,newer=0;int valid=pearl_pyramid_expected(points,x,y,&old),fast=pearl_pyramid_expected_prepared(&ref,x,y,&newer);
   assert(valid==fast);if(valid)assert(old==newer);++comparisons;
  }
 }
 printf("PASS:20s absolute pacing,late-frame handling,aspect ratio,and%u exact reference comparisons\n",comparisons);
}
'''
  with tempfile.TemporaryDirectory() as d:
   p=Path(d);(p/'test.c').write_text(source)
   subprocess.run([os.environ.get('HOST_CC','cc'),'-std=c11','-O2','-Wall','-Wextra','-Werror','-fsanitize=address,undefined','-I'+str(ROOT/'build/pearl-gpu-app'),'-I'+str(ROOT/'out/pearl/gpu-usertest-src'),str(p/'test.c'),'-lm','-o',str(p/'test')],check=True)
   subprocess.run([str(p/'test')],check=True,timeout=60)
if __name__=='__main__':unittest.main()
