"""Read-only GPU diagnostic: fixed-size sampler and actual gated/bounded probe."""
from pathlib import Path
import os,subprocess,tempfile,unittest
from test_pearl_native import function
ROOT=Path(__file__).resolve().parents[2]
class ReadbackTests(unittest.TestCase):
 def compile_run(self,source):
  with tempfile.TemporaryDirectory() as directory:
   p=Path(directory);(p/'test.cpp').write_text(source)
   subprocess.run([os.environ.get('HOST_CXX','c++'),'-std=c++17','-O2','-Wall','-Wextra','-Werror','-fsanitize=address,undefined','-I'+str(ROOT/'application/include'),str(p/'test.cpp'),'-o',str(p/'test')],check=True)
   subprocess.run([str(p/'test')],check=True,timeout=30)
 def test_sampler_is_bounded_and_read_only(self):
  self.compile_run(r'''
#include <lk/pearl_gpu_readback.h>
#include <cassert>
#include <cstring>
#include <sys/mman.h>
#include <unistd.h>
int main(){
 size_t page=size_t(sysconf(_SC_PAGESIZE));assert(page>=4096);
 auto *region=static_cast<uint8_t *>(mmap(nullptr,page*3,PROT_NONE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0));assert(region!=MAP_FAILED);
 assert(!mprotect(region+page,page,PROT_READ|PROT_WRITE));
 auto *p=reinterpret_cast<uint32_t *>(region+2*page-4096);pearl_gpu_readback r{};
 for(unsigned i=0;i<1024;++i)p[i]=i*i+7;
 assert(!mprotect(region+page,page,PROT_READ));
 assert(!pearl_gpu_readback_sample(p,1024,&r)&&r.correct==1024&&!r.poison&&!r.other);for(unsigned mask:r.correct_mask)assert(mask==0xffffffffU);
 assert(pearl_gpu_readback_sample(p,1023,&r)==-1&&pearl_gpu_readback_sample(p,1025,&r)==-1&&pearl_gpu_readback_sample(nullptr,1024,&r)==-1&&pearl_gpu_readback_sample(p,1024,nullptr)==-1);
 assert(!mprotect(region+page,page,PROT_READ|PROT_WRITE));
 for(unsigned i=0;i<1024;++i)p[i]=i%2?i*i+7:0xdeadbeef;
 assert(!mprotect(region+page,page,PROT_READ));
 assert(!pearl_gpu_readback_sample(p,1024,&r)&&r.correct==512&&r.poison==512&&!r.other);for(unsigned mask:r.correct_mask)assert(mask==0xaaaaaaaaU);
 assert(!mprotect(region+page,page,PROT_READ|PROT_WRITE));memset(p,0,4096);assert(!pearl_gpu_readback_sample(p,1024,&r)&&r.other==1024);assert(!munmap(region,page*3));
}
''')
 def test_actual_probe_gates_limits_and_no_buffer_writes(self):
  native=(ROOT/'application/gpu/pearl_native.cpp').read_text()
  body=function(native,'void MaliClient::readbackProbe(')
  assembly='__asm__ volatile("at s1e1r, %1\\n\\tisb\\n\\tmrs %0, par_el1" : "=r"(par) : "r"(view) : "memory");'
  self.assertIn(assembly,body)
  body=body.replace(assembly,'++translations; par = par_fault ? 1 : 0x4400000050000000ULL;')
  model=r'''
#include <lk/pearl_gpu_readback.h>
#include <cassert>
#include <cstring>
#include <cstdarg>
#include <cstdio>
#include <string>
static bool gPoisoned,par_fault;static unsigned translations,status_updates;static std::string logs;
static int diagnostic(const char *fmt,...){char text[512];va_list args;va_start(args,fmt);int n=vsnprintf(text,sizeof(text),fmt,args);va_end(args);assert(n>=0&&n<int(sizeof(text)));logs+=text;return n;}
struct Bo{bool host;uint8_t *kva;uint64_t size;};
struct MapRec{uint64_t va,size,boOffset;Bo *bo;};
struct Ctx{unsigned mapCount;MapRec *maps;};
struct RingOutput{uint64_t extract;};struct Mem{uint8_t *kva;};
struct CsOutput{uint64_t statusCmdPtr;unsigned fault,fatal,statusScoreboards,statusBlockedReason;};
struct SlotView{};struct CsView{CsOutput *out;};static CsOutput output{};
struct Queue{uint64_t seqno,insert;};struct Hw{Mem iface[4];};
struct Group{unsigned csg,queues;Ctx *ctx;Mem sync;Queue q[4];Hw *hw;};
constexpr unsigned kNoSlot=~0U;
static bool csgStatusUpdate(unsigned){++status_updates;return true;}
static bool slotView(unsigned,SlotView &){return true;}
static bool csView(SlotView &,unsigned,CsView &c){c.out=&output;return true;}
struct MaliClient{bool readbackProbed=false;char ownerName[17]="gpu-test";unsigned boSubmits=1;void readbackProbe(Group &g);};
#define printf diagnostic
BODY
#undef printf
int main(){
 alignas(8) uint32_t words[16384];for(unsigned i=0;i<16384;++i)words[i]=i%1024*(i%1024)+7;
 for(unsigned i=0;i<16;++i)words[i]=0xdeadbeef;
 uint32_t saved[16384];memcpy(saved,words,sizeof(words));
 Bo bo{false,reinterpret_cast<uint8_t *>(words),sizeof(words)};MapRec maps[80];for(auto &m:maps)m={0x800000000000,4096,0,&bo};Ctx ctx{1,maps};
 alignas(8) uint8_t iface[8192]={},sync[64]={};Hw hw{};hw.iface[0]={iface};Group g{};g.csg=0;g.queues=1;g.ctx=&ctx;g.hw=&hw;g.sync={sync};
 MaliClient c;c.readbackProbe(g);assert(c.readbackProbed&&translations==1&&status_updates==1&&logs.find("correct=1008 poison=16 other=0")!=std::string::npos&&logs.find("candidates=1")!=std::string::npos&&!memcmp(saved,words,sizeof(words)));c.readbackProbe(g);assert(translations==1);
 for(unsigned mode=0;mode<4;++mode){MaliClient gate;unsigned before=status_updates;if(mode==0)strcpy(gate.ownerName,"backboardd");if(mode==1)gate.boSubmits=0;if(mode==2)gPoisoned=true;if(mode==3)g.ctx=nullptr;gate.readbackProbe(g);assert(status_updates==before);gPoisoned=false;g.ctx=&ctx;}
 translations=0;logs.clear();ctx.mapCount=80;MaliClient many;many.readbackProbe(g);assert(translations==4&&logs.find("candidates=4")!=std::string::npos);
 for(auto &v:words){v=0;}
 translations=0;logs.clear();MaliClient junk;junk.readbackProbe(g);assert(translations==64&&logs.find("windows=64 candidates=0")!=std::string::npos);
 bo.host=true;translations=0;MaliClient host;host.readbackProbe(g);assert(!translations);bo.host=false;
 ctx.mapCount=1;maps[0].boOffset=sizeof(words);translations=0;MaliClient invalid;invalid.readbackProbe(g);assert(!translations);maps[0].boOffset=0;
 par_fault=true;translations=0;logs.clear();MaliClient fault;fault.readbackProbe(g);assert(translations==1&&logs.find("candidates=0")!=std::string::npos);
}
'''.replace('BODY',body)
  self.compile_run(model)
if __name__=='__main__':unittest.main()
