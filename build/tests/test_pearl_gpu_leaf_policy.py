#!/usr/bin/env python3
"""Check the real cached/NC client-map policy, permissions and rollback."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from test_pearl_gpu_readback import function

ROOT=Path(__file__).resolve().parents[2]

class LeafPolicyTests(unittest.TestCase):
    def test_actual_client_mapping_policy_pages_blocks_permissions_and_rollback(self):
        body=function((ROOT/'application/gpu/pearl_native.cpp').read_text(),'IOReturn ctxMapBo(')
        harness=r'''
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <cstdio>
using IOReturn=int;constexpr int kIOReturnSuccess=0,kIOReturnBadArgument=1,kIOReturnNoSpace=2,kIOReturnNoMemory=3,kIOReturnTimeout=4;
constexpr unsigned MALI_BIND_READONLY=1,MALI_BIND_NOEXEC=2,MALI_BIND_UNCACHED=4;
constexpr uint64_t kPteRdOnly=1ULL<<7,kPteXn=1ULL<<54;
constexpr uint64_t kLeafCached=0x1000|kPteXn,kLeafData=0x2000|kPteXn;
struct Bo{uint64_t size;uint64_t *pages;bool readOnly;};
struct Pt{};struct MapRec{uint64_t va,size;};
struct Ctx{uint64_t userVaRange;unsigned mapCount;MapRec maps[4];Pt pt;};
struct Entry{uint64_t va,pa,leaf;};
static std::vector<Entry> mapped;static unsigned mode,flushes,blocks;
static int fail_after=-1;static bool flush_ok=true,add_ok=true;
static uint64_t gBindPages[2],gBindBlocks,unmap_va,unmap_size;
static int PE_parse_boot_argn(const char *name,void *out,unsigned size){assert(size==sizeof(unsigned));
 if(!strcmp(name,"mali-leaf")){*(unsigned*)out=mode;return 1;}assert(!strcmp(name,"mali-blocks"));return 0;}
static bool ptMap(Pt&,uint64_t va,uint64_t pa,uint64_t leaf){
 if(fail_after>=0 && mapped.size()==(unsigned)fail_after)return false;
 mapped.push_back({va,pa,leaf});return true;}
static bool ptMapBlock(Pt &pt,uint64_t va,uint64_t pa,uint64_t leaf){++blocks;return ptMap(pt,va,pa,leaf);}
static void vmUnmap(Pt&,uint64_t va,uint64_t size){unmap_va=va;unmap_size=size;mapped.clear();}
static bool mapAdd(Ctx &c,uint64_t va,uint64_t size,uint64_t,Bo*){
 if(!add_ok)return false;assert(c.mapCount<4);c.maps[c.mapCount++]={va,size};return true;}
static bool ctxFlush(Ctx&){++flushes;return flush_ok;}
ACTUAL
static void reset(){mapped.clear();flushes=blocks=0;fail_after=-1;flush_ok=add_ok=true;unmap_va=unmap_size=0;}
int main(int argc,char **argv){assert(argc==2);mode=(unsigned)atoi(argv[1]);
 uint64_t pages[512];for(unsigned i=0;i<512;++i)pages[i]=0x50000000ULL+4096*i;
 Bo bo{sizeof(pages)/sizeof(pages[0])*4096,pages,false};
 const uint64_t va=0x70000000ULL;
 for(unsigned flags=0;flags<8;++flags){reset();Ctx c{1ULL<<47,0,{}, {}};
  assert(ctxMapBo(c,&bo,4096,va,8192,flags)==kIOReturnSuccess);
  const bool nc=mode==1?false:mode==3?bool(flags&MALI_BIND_UNCACHED):true;
  uint64_t expected=nc?kLeafData:kLeafCached;if(flags&MALI_BIND_READONLY)expected|=kPteRdOnly;
  if(!(flags&MALI_BIND_NOEXEC))expected&=~kPteXn;
  assert(mapped.size()==2&&flushes==1&&c.mapCount==1&&!blocks);
  for(unsigned i=0;i<2;++i)assert(mapped[i].va==va+4096*i&&mapped[i].pa==pages[i+1]&&mapped[i].leaf==expected);
 }
 reset();Ctx c{1ULL<<47,0,{}, {}};bo.readOnly=true;
 assert(ctxMapBo(c,&bo,0,va,2*1024*1024,MALI_BIND_NOEXEC)==0);
 assert(blocks==1&&mapped.size()==1&&(mapped[0].leaf&kPteRdOnly)&&(mapped[0].leaf&kPteXn));bo.readOnly=false;
 for(unsigned bad=0;bad<6;++bad){reset();Ctx x{1ULL<<47,0,{}, {}};
  int result;
  if(bad==0)result=ctxMapBo(x,nullptr,0,va,4096,0);
  else if(bad==1)result=ctxMapBo(x,&bo,1,va,4096,0);
  else if(bad==2)result=ctxMapBo(x,&bo,0,va+1,4096,0);
  else if(bad==3)result=ctxMapBo(x,&bo,bo.size,va,4096,0);
  else if(bad==4)result=ctxMapBo(x,&bo,0,x.userVaRange,4096,0);
  else result=ctxMapBo(x,&bo,0,va,0,0);
  assert(result==kIOReturnBadArgument&&mapped.empty()&&!flushes);
 }
 reset();c=Ctx{1ULL<<47,1,{{va,8192}}, {}};assert(ctxMapBo(c,&bo,0,va+4096,4096,0)==kIOReturnNoSpace&&mapped.empty());
 reset();c=Ctx{1ULL<<47,0,{}, {}};fail_after=1;
 assert(ctxMapBo(c,&bo,0,va,8192,0)==kIOReturnNoMemory&&unmap_va==va&&unmap_size==4096&&mapped.empty()&&!c.mapCount);
 reset();c=Ctx{1ULL<<47,0,{}, {}};add_ok=false;
 assert(ctxMapBo(c,&bo,0,va,8192,0)==kIOReturnNoMemory&&unmap_size==8192&&mapped.empty());
 reset();c=Ctx{1ULL<<47,0,{}, {}};flush_ok=false;
 assert(ctxMapBo(c,&bo,0,va,4096,0)==kIOReturnTimeout&&c.mapCount==1&&mapped.size()==1);
 printf("GPU leaf policy mode%u: actual pages/blocks, cache selection, permissions, bounds and rollback PASS\n",mode);
}
'''
        harness=harness.replace('if(!add_ok)return false;assert','if(!add_ok)return false;\n assert')
        with tempfile.TemporaryDirectory() as d:
            p=Path(d);(p/'leaf.cpp').write_text(harness.replace('ACTUAL',body))
            subprocess.run([os.environ.get('HOST_CXX','c++'),'-std=c++17','-Wall','-Wextra','-Werror',
                '-fsanitize=address,undefined','-g',str(p/'leaf.cpp'),'-o',str(p/'leaf')],check=True)
            for mode in ['0','1','2','3']:
                subprocess.run([str(p/'leaf'),mode],check=True,timeout=20)

if __name__=='__main__':unittest.main()
