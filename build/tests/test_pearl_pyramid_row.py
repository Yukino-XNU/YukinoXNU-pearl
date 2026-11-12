"""Prove the row oracle keeps every original pixel decision."""
from pathlib import Path
import os,subprocess,tempfile,unittest
ROOT=Path(__file__).resolve().parents[2]
class RowOracleTests(unittest.TestCase):
 def test_exact_rows_against_original_oracle_and_guard_bounds(self):
  source=r'''
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>
#include "pyramid-row.h"
int main(void){
 size_t page=(size_t)sysconf(_SC_PAGESIZE),bytes=(sizeof(struct pearl_pyramid_row)+page-1)&~(page-1);
 unsigned char *region=mmap(NULL,bytes+page*2,PROT_NONE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);assert(region!=MAP_FAILED);
 assert(!mprotect(region+page,bytes,PROT_READ|PROT_WRITE));
 struct pearl_pyramid_row *row=(void*)(region+page+bytes-sizeof(*row));
 unsigned long long comparisons=0;
 for(unsigned frame=0;frame<97;++frame){
  unsigned width=frame<90?128:1080,height=frame<90?128:820;
  float matrix[16],points[4][3];pearl_pyramid_matrix(frame<90?(float)frame*0.173f:(float)(frame-90)*1.0471975512f,matrix);pearl_pyramid_aspect(matrix,width,height);pearl_pyramid_project(matrix,points,width,height);
  struct pearl_pyramid_reference reference;pearl_pyramid_prepare_reference(&reference,points);
  for(unsigned y=0;y<height;++y){
   assert(!pearl_pyramid_reference_row(&reference,y,width,row));
   for(unsigned x=0;x<width;++x){uint32_t color=0;int valid=pearl_pyramid_expected(points,x,y,&color);
    assert(valid==(row->valid[x]!=0));if(valid)assert(color==row->colors[x]);++comparisons;}
  }
 }
 /* Degenerate/small and near-horizontal edges retain the original rules. */
 for(unsigned n=0;n<20;++n){float points[4][3]={{1,1,.1f},{5,1,.3f},{3,5,.2f},{3,3,.4f}};
  points[1][1]+=(float)n*0.00001f;
  if(n==19)for(unsigned i=0;i<4;++i){points[i][0]=3;points[i][1]=3;}
  struct pearl_pyramid_reference reference;pearl_pyramid_prepare_reference(&reference,points);
  for(unsigned y=0;y<8;++y){assert(!pearl_pyramid_reference_row(&reference,y,8,row));for(unsigned x=0;x<8;++x){uint32_t color=0;int valid=pearl_pyramid_expected(points,x,y,&color);assert(valid==(row->valid[x]!=0));if(valid)assert(color==row->colors[x]);}}
 }
 struct pearl_pyramid_reference empty={0};
 assert(pearl_pyramid_reference_row(NULL,0,1,row)==-1);
 assert(pearl_pyramid_reference_row(&empty,0,1,NULL)==-1);
 assert(pearl_pyramid_reference_row(&empty,0,0,row)==-1);
 assert(pearl_pyramid_reference_row(&empty,0,1081,row)==-1);
 empty.points[0][0]=NAN;assert(pearl_pyramid_reference_row(&empty,0,1080,row)==-1);
 assert(!munmap(region,bytes+page*2));
 printf("PASS:row oracle matches%llu original pixel decisions;large/small/degenerate/near-horizontal cases and guards\n",comparisons);
}
'''
  with tempfile.TemporaryDirectory() as d:
   p=Path(d);(p/'test.c').write_text(source)
   subprocess.run([os.environ.get('HOST_CC','cc'),'-D_GNU_SOURCE','-std=c11','-O2','-Wall','-Wextra','-Werror','-fsanitize=address,undefined','-I'+str(ROOT/'build/pearl-gpu-app'),'-I'+str(ROOT/'out/pearl/gpu-usertest-src'),str(p/'test.c'),'-lm','-o',str(p/'test')],check=True)
   subprocess.run([str(p/'test')],check=True,timeout=60)
if __name__=='__main__':unittest.main()
