/* Exercise the production digitizer frame builder with cropped coordinates. */
#include <cassert>
#include <cstdint>
#include <map>
#include <vector>
#include <lk/xnu_viewport.h>
#include <lk/simplefb.h>
#include <lk/goodix.h>
using UInt32=uint32_t;using IOFixed=int32_t;
FIELDS
constexpr bool TRUE=true;
static void IOLockLock(void *){}static void IOLockUnlock(void *){}
static void IOLog(const char *,...){}
static uint64_t mach_absolute_time(){return 1;}
static lk_framebuffer panel={0,0,1080,2460,4352,LK_PIXEL_XRGB8888};
static int yukino_console_framebuffer(lk_framebuffer *out){*out=panel;return 0;}
struct IOHIDEvent {
 std::map<int,int64_t> values;std::vector<IOHIDEvent> children;
 static IOHIDEvent *digitizerEvent(uint64_t,unsigned,unsigned,bool,unsigned,IOFixed x,IOFixed y){
  auto *e=new IOHIDEvent;e->values[kIOHIDEventFieldDigitizerX]=x;e->values[kIOHIDEventFieldDigitizerY]=y;return e;
 }
 void setIntegerValue(int field,int64_t v){values[field]=v;}
 void setFixedValue(int field,IOFixed v){values[field]=v;}
 void appendChild(IOHIDEvent *e){children.push_back(*e);}
 void release(){delete this;}
};
struct YukinoHIDTouch {
 void *fLock=nullptr;bool fDown[10]={},fEdge[10]={};IOFixed fX[10]={},fY[10]={};
 uint32_t fCanvasW=1125,fCanvasH=2436,fSent=0;IOHIDEvent delivered;
 bool fFullCanvas=false;
 void dispatchEvent(IOHIDEvent *e){delivered=*e;}
 void frame(const lk_touch_frame &,UInt32,UInt32);
};
ACTUAL_FRAME
int main(){
 YukinoHIDTouch t;lk_touch_frame r={};r.mask=1;r.x[0]=0;r.y[0]=1230;t.frame(r,1080,2460);
 assert(t.fSent==1&&t.fDown[0]&&t.delivered.children.size()==1);
 auto child=t.delivered.children[0];
 assert(child.values[kIOHIDEventFieldDigitizerX]==(28ULL*65536/1137));
 assert(child.values[kIOHIDEventFieldDigitizerY]==32768);
 assert(child.values[kIOHIDEventFieldDigitizerTouch]==1);
 r.mask=3;r.x[0]=540;r.y[0]=2000;r.x[1]=1079;r.y[1]=100;
 t.frame(r,1080,2460);assert(t.fSent==2&&t.delivered.children.size()==2);
 for(unsigned i=0;i<2;++i){
  const auto &c=t.delivered.children[i].values;
  assert(c.at(kIOHIDEventFieldDigitizerX)==lk_xnu_viewport_axis(r.x[i],1080,1080,-28,1137));
  assert(c.at(kIOHIDEventFieldDigitizerY)==lk_xnu_viewport_axis(r.y[i],2460,2460,0,2460));
 }
 IOFixed last=t.fX[0];r.mask=0;t.frame(r,1080,2460);
 assert(t.fSent==3&&!t.fDown[0]&&!t.fDown[1]&&t.fX[0]==last);
 assert(t.delivered.children.size()==2&&t.delivered.values[kIOHIDEventFieldDigitizerTouch]==0);
 for(auto &c:t.delivered.children)assert(c.values[kIOHIDEventFieldDigitizerTouch]==0);
 t.frame(r,1080,2460);assert(t.fSent==3);
 t.frame(r,0,2460);assert(t.fSent==3);
 t.fCanvasW=1080;t.fCanvasH=2460;r.mask=1;r.x[0]=540;r.y[0]=1230;
 t.frame(r,1080,2460);assert(t.fSent==4&&t.fX[0]==32768&&t.fY[0]==32768);
 t.fCanvasW=1125;t.fCanvasH=2436;t.fFullCanvas=true;
 for(unsigned x=0;x<1080;++x){
  r.x[0]=x;r.y[0]=1230;t.frame(r,1080,2460);
  assert(t.fX[0]==(IOFixed)((uint64_t)x*65536/1080));
  assert(t.fY[0]==32768);
 }
 r.x[0]=0;r.y[0]=0;t.frame(r,1080,2460);
 assert(t.fX[0]==0&&t.fY[0]==0);
 r.x[0]=1079;r.y[0]=2459;t.frame(r,1080,2460);
 assert(t.fX[0]==(IOFixed)(1079ULL*65536/1080));
 assert(t.fY[0]==(IOFixed)(2459ULL*65536/2460));
 // Increasing the logical height must preserve the physical input span.
 t.fCanvasH=2562;
 for(unsigned y=0;y<2460;++y){
  r.x[0]=540;r.y[0]=y;t.frame(r,1080,2460);
  assert(t.fX[0]==32768);
  assert(t.fY[0]==(IOFixed)((uint64_t)y*65536/2460));
 }
}
