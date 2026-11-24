// SPDX-License-Identifier: MIT
// Pearl Metal discovery adapter. The frontend and runtime keep their own notices.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOKit/IOKitLib.h>
#import <IOSurface/IOSurfaceRef.h>
#include <lk/mali_uapi.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include "NativeBridgeMetalFrontend.h"
#include "bridge/NativeMetalBridge.h"
#include "phase.h"
#include "options.h"

static_assert(sizeof(((mali_log_in *)nullptr)->text)==PEARL_METAL_LOG_BYTES,"Metal log ABI changed");

static const char *const loader="/usr/lib/libpearl-panvk.dylib";
static pthread_mutex_t logLock=PTHREAD_MUTEX_INITIALIZER;
static io_connect_t logConnection;
static void metalLog(const char *format,...) __attribute__((format(printf,1,2)));
static void metalLog(const char *format,...){
 pthread_mutex_lock(&logLock);
 if(!logConnection){
  io_service_t service=IOServiceGetMatchingService(MACH_PORT_NULL,IOServiceMatching(MALI_SERVICE));
  if(service){IOServiceOpen(service,mach_task_self(),0,&logConnection);IOObjectRelease(service);}
 }
 mali_log_in record={};va_list args;va_start(args,format);vsnprintf(record.text,sizeof(record.text),format,args);va_end(args);
 if(logConnection)IOConnectCallStructMethod(logConnection,MALI_LOG,&record,sizeof(record),NULL,NULL);
 pthread_mutex_unlock(&logLock);
}
static void frontendLog(const char *line){metalLog("Pearl Metal: %s",line);}
static void missing(const char *klass,const char *selector){metalLog("Pearl Metal: missing %s %s",klass,selector);}
extern "C" void pearl_metal_install_coreimage_compat(void);
extern "C" void pearl_metal_coreimage_log(const char *line){metalLog("PearlCoreImage: %s",line);}
static const char *cacheDirectory(void){
 static NSString *path;
 if(!path){
  path=[NSHomeDirectory() stringByAppendingPathComponent:@"Library/Caches/org.pearl.metal"];
  NSError *error=nil;
  if(![[NSFileManager defaultManager]createDirectoryAtPath:path withIntermediateDirectories:YES attributes:@{NSFilePosixPermissions:@0700} error:&error]){
   metalLog("Pearl Metal: cache directory unavailable");return NULL;
  }
 }
 struct stat st;const char *name=path.fileSystemRepresentation;
 return !lstat(name,&st)&&S_ISDIR(st.st_mode)&&st.st_uid==getuid()&&!access(name,W_OK)?name:NULL;
}
@interface _MTLDevice:NSObject
@end
@interface NativeMaliMetalDevice:_MTLDevice
-(id)initWithAcceleratorPort:(unsigned)port;
@end
static void phaseLog(void *,const char *line){metalLog("%s",line);}
static void *statusThread(void *){
 metalLog("Pearl Metal counters: c=committed/failed d=completed p=pipelines x=problems R=render-passes D=draws F=fullscreen-passes M=max-pass-Kpixels C=dispatches B=blits");
 metalLog("Pearl Metal phase units=100us i=retained-record t=commit rep=commit-to-replay sub=submit sch=commit-to-scheduled st=commit-to-GPU gpu=duration ctc=commit-to-callback");
 metalLog("Pearl Metal phase: st/sch=-1 means unavailable; GPU times follow the runtime timestamp mode; each 5s logs at most 10 records plus 2 overrun notices");
 uint64_t timelineCursor=0;
 for(;;){
  sleep(5);
  char text[512]={};
  native_bridge_metal_status(text,sizeof text);
  metalLog("Pearl Metal status: %.420s",text);
  // Existing frontend counters distinguish completion delay, waits, imported
  // resource lifetime and texture copies without adding work to the draw path.
  char telemetry[8192]={};
  native_bridge_metal_telemetry(telemetry,sizeof telemetry);
  unsigned lines=0;
  for(char *line=telemetry;*line && lines<16;){
   char *end=strchr(line,'\n');if(end)*end=0;
   if((line[1]==' ' && strchr("GJNVLFW",line[0])) || !strncmp(line,"Wb ",3)){
    metalLog("Pearl Metal detail: %.90s",line);++lines;
   }
   if(!end)break;
   line=end+1;
  }
  pearl_metal_phase_drain(&timelineCursor,native_bridge_metal_timeline,phaseLog,NULL);
 }
 return NULL;
}

static void configureRuntimeOptions(bool compositor)
{
 char args[2048] = {};
 size_t length = sizeof(args) - 1;
 if (sysctlbyname("kern.bootargs", args, &length, NULL, 0) != 0)
  args[0] = 0;
 args[sizeof(args) - 1] = 0;
 struct pearl_metal_options options = pearl_metal_options_resolve(args, compositor);
 setenv("M2V_YCBCR_FILTER", options.device_filter ? "device" : "exact",
     (int)options.filter_override);
 if (compositor) {
  char priority[8];
  snprintf(priority, sizeof(priority), "%u", options.encode_priority);
  setenv("NATIVE_METAL_ASYNC_FLUSH", options.async_flush ? "1" : "0",
      (int)options.flush_override);
  setenv("NATIVE_METAL_ENCODE_PRIORITY", priority, (int)options.priority_override);
 }
 metalLog("Pearl Metal options: ycbcr=%s aflush=%s epri=%s",
     getenv("M2V_YCBCR_FILTER") ?: "exact",
     getenv("NATIVE_METAL_ASYNC_FLUSH") ?: "0",
     getenv("NATIVE_METAL_ENCODE_PRIORITY") ?: "default");
}

@implementation NativeMaliMetalDevice
-(id)initWithAcceleratorPort:(unsigned)port{
 self=[super init];
 const char *process=getprogname();
 if(!self||!port||!process)return nil;
 const bool compositor=!strcmp(process,"backboardd");
 if(!pearl_metal_client_allowed(process))return nil;
 static id device;static BOOL attempted;
 @synchronized([NativeMaliMetalDevice class]){
  if(attempted)return device;attempted=YES;
  const char *cache=cacheDirectory();if(!cache||access(loader,R_OK))return nil;
  uint64_t registryID=0;if(IORegistryEntryGetRegistryEntryID(port,&registryID)!=KERN_SUCCESS)return nil;
  native_bridge_metal_set_console(frontendLog);
  native_bridge_metal_problem_hook=frontendLog;
  configureRuntimeOptions(compositor);
  pearl_metal_install_coreimage_compat();
  // Ask QuartzCore to use linear surfaces. No binary offsets or process writes.
  if(compositor)setenv("CA_DISABLE_FRAMEBUFFER_COMPRESSION","1",1);
  // Keep the runtime's scheduling after actual submission. Completion remains
  // a separate event; the diagnostic timeline does not change either callback.
  @try{device=native_bridge_metal_open(loader,cache,registryID,missing);}
  @catch(NSException *error){metalLog("Pearl Metal: device exception %s",error.name.UTF8String);device=nil;}
  metalLog("Pearl Metal: %s device=%s OS=%s",process,device?"ready":"unavailable",NSProcessInfo.processInfo.operatingSystemVersionString.UTF8String);
  if(device&&compositor){
   static bool statusStarted;
   if(!statusStarted){statusStarted=true;pthread_t thread;if(!pthread_create(&thread,NULL,statusThread,NULL))pthread_detach(thread);}
  }
  return device;
 }
}
@end
static void selftestMark(uint32_t stage){metalLog("Pearl Metal selftest stage=%x",stage);}
extern "C" __attribute__((visibility("default"))) int pearl_metal_selftest(void){@autoreleasepool{
 const char *cache=cacheDirectory();if(!cache)return 1;
 NmbSelftest result={};
 uint32_t code=nmb_selftest(loader,cache,NULL,0,selftestMark,&result);
 metalLog("Pearl Metal selftest result=%u stage=%x compute_bad=%u render_bad=%u import_bad=%u %s",code,result.stage,result.compute_bad,result.render_bad,result.import_bad,result.message);
 if(code)return (int)code;
 // Exercise the actual Objective-C frontend and the device's IOSurface ABI,
 // without publishing a Metal accelerator to the system compositor yet.
 native_bridge_metal_set_console(frontendLog);
 id<MTLDevice> device=native_bridge_metal_open(loader,cache,0,missing);
 if(!device){metalLog("Pearl Metal ObjC selftest: no compatible device");return 2;}
 IOSurfaceRef surface=IOSurfaceCreate((__bridge CFDictionaryRef)@{
  (__bridge NSString *)kIOSurfaceWidth:@64,(__bridge NSString *)kIOSurfaceHeight:@64,
  (__bridge NSString *)kIOSurfaceBytesPerElement:@4,(__bridge NSString *)kIOSurfaceBytesPerRow:@256,
  (__bridge NSString *)kIOSurfaceAllocSize:@16384,(__bridge NSString *)kIOSurfacePixelFormat:@(0x42475241U)});
 if(!surface){metalLog("Pearl Metal ObjC selftest: IOSurfaceCreate failed");return 3;}
 int verdict=4;
 @try{
  MTLTextureDescriptor *desc=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64 height:64 mipmapped:NO];
  desc.storageMode=MTLStorageModeShared;desc.usage=MTLTextureUsageRenderTarget;
  id<MTLTexture> texture=[device newTextureWithDescriptor:desc iosurface:surface plane:0];
  id<MTLCommandQueue> queue=[device newCommandQueue];
  id<MTLCommandBuffer> command=[queue commandBuffer];
  if(texture&&queue&&command){
   MTLRenderPassDescriptor *pass=[MTLRenderPassDescriptor renderPassDescriptor];
   pass.colorAttachments[0].texture=texture;pass.colorAttachments[0].loadAction=MTLLoadActionClear;
   pass.colorAttachments[0].storeAction=MTLStoreActionStore;pass.colorAttachments[0].clearColor=MTLClearColorMake(1,0,0,1);
   id<MTLRenderCommandEncoder> encoder=[command renderCommandEncoderWithDescriptor:pass];
   if(encoder){
    [encoder endEncoding];[command commit];[command waitUntilCompleted];
    uint32_t seed=0;
    if(command.status==MTLCommandBufferStatusCompleted&&!IOSurfaceLock(surface,kIOSurfaceLockReadOnly,&seed)){
     unsigned wrong=0;const unsigned char *base=(const unsigned char *)IOSurfaceGetBaseAddress(surface);
     size_t pitch=IOSurfaceGetBytesPerRow(surface);
     if(base&&pitch>=256){for(unsigned y=0;y<64;++y)for(unsigned x=0;x<64;++x){uint32_t pixel;memcpy(&pixel,base+y*pitch+x*4,4);if(pixel!=0xffff0000U)++wrong;}}
     else wrong=4096;
     if(IOSurfaceUnlock(surface,kIOSurfaceLockReadOnly,&seed))++wrong;
     metalLog("Pearl Metal ObjC IOSurface selftest: 4096 pixels wrong=%u status=%lu",wrong,(unsigned long)command.status);
     verdict=wrong?5:0;
    }else metalLog("Pearl Metal ObjC selftest: command failed status=%lu",(unsigned long)command.status);
   }
  }
 }@catch(NSException *error){metalLog("Pearl Metal ObjC selftest exception %s",error.name.UTF8String);}
 CFRelease(surface);return verdict;
}}
