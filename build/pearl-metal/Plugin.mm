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
#include <sys/stat.h>
#include <unistd.h>
#include "NativeBridgeMetalFrontend.h"
#include "bridge/NativeMetalBridge.h"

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
static void *statusThread(void *){
 for(;;){
  sleep(5);
  char text[512]={};
  native_bridge_metal_status(text,sizeof text);
  uint64_t work[10]={};
  const bool has=native_bridge_metal_work_stats(work);
  metalLog("Pearl Metal status: %.420s work=%d %llu %llu %llu %llu",text,has?1:0,
   (unsigned long long)work[0],(unsigned long long)work[1],(unsigned long long)work[2],(unsigned long long)work[3]);
 }
 return NULL;
}
@implementation NativeMaliMetalDevice
-(id)initWithAcceleratorPort:(unsigned)port{
 self=[super init];if(!self||!port||strcmp(getprogname(),"backboardd"))return nil;
 static id device;static BOOL attempted;
 @synchronized([NativeMaliMetalDevice class]){
  if(attempted)return device;attempted=YES;
  const char *cache=cacheDirectory();if(!cache||access(loader,R_OK))return nil;
  uint64_t registryID=0;if(IORegistryEntryGetRegistryEntryID(port,&registryID)!=KERN_SUCCESS)return nil;
  native_bridge_metal_set_console(frontendLog);
  native_bridge_metal_problem_hook=frontendLog;
  // Ask QuartzCore to use linear surfaces. No binary offsets or process writes.
  setenv("CA_DISABLE_FRAMEBUFFER_COMPRESSION","1",1);
  // Scheduling callbacks are delivered at commit (the runtime's default), so a
  // display frame never waits on a deferred completion that no one releases.
  @try{device=native_bridge_metal_open(loader,cache,registryID,missing);}
  @catch(NSException *error){metalLog("Pearl Metal: device exception %s",error.name.UTF8String);device=nil;}
  metalLog("Pearl Metal: backboardd device=%s OS=%s",device?"ready":"unavailable",NSProcessInfo.processInfo.operatingSystemVersionString.UTF8String);
  if(device){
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
