// SPDX-License-Identifier: MIT
// Pearl Metal discovery adapter. The frontend and runtime keep their own notices.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOKit/IOKitLib.h>
#import <IOSurface/IOSurfaceRef.h>
#include <lk/mali_uapi.h>
#include <mach/mach.h>
#include <mach/task_info.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <dlfcn.h>
#include <notify.h>
#include <objc/message.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <time.h>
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
/* These few startup records let the kernel's crash PCs name an exact local
 * binary. No signal handler or work is added to the rendering path. */
static void logDynamicImageMaps(void)
{
 const uint32_t count=_dyld_image_count();
 unsigned reported=0;
 for(uint32_t index=0;index<count&&reported<12;++index){
  const char *path=_dyld_get_image_name(index);
  if(!path||(!strstr(path,"/PearlMetal.bundle/PearlMetal")&&
     !strstr(path,"/libpearl")))continue;
  const struct mach_header *header=_dyld_get_image_header(index);
  if(!header||header->magic!=MH_MAGIC_64)continue;
  const struct mach_header_64 *image=(const struct mach_header_64 *)header;
  const uint8_t *cursor=(const uint8_t *)(image+1);
  const uint8_t *end=cursor+image->sizeofcmds;
  char uuid[33]="missing";
  for(uint32_t command=0;command<image->ncmds;++command){
   if((size_t)(end-cursor)<sizeof(struct load_command))break;
   const struct load_command *item=(const struct load_command *)cursor;
   if(item->cmdsize<sizeof(*item)||item->cmdsize>(size_t)(end-cursor))break;
   if(item->cmd==LC_UUID&&item->cmdsize>=sizeof(struct uuid_command)){
    const struct uuid_command *identity=(const struct uuid_command *)item;
    for(unsigned byte=0;byte<16;++byte)
     snprintf(uuid+2*byte,3,"%02x",identity->uuid[byte]);
    break;
   }
   cursor+=item->cmdsize;
  }
  const char *name=strrchr(path,'/');name=name?name+1:path;
  metalLog("Pearl Metal image: pid=%d name=%.48s header=%p slide=%#llx uuid=%s",
      getpid(),name,(const void *)header,
      (unsigned long long)_dyld_get_image_vmaddr_slide(index),uuid);
  ++reported;
 }
}
/* User-requested restart without another button sequence: the USB shell drops
 * this marker, and the plugin's own thread reboots the device. */
extern "C" int reboot(int);
#define RB_QUICK 0x400
static void registerAppFromMarker(const char *marker){
 char buf[512]={};
 FILE *f=fopen(marker,"r");
 if(!f)return;
 size_t n=fread(buf,1,sizeof(buf)-1,f);
 fclose(f);
 unlink(marker);
 while(n>0&&(buf[n-1]=='\n'||buf[n-1]=='\r'||buf[n-1]==' '||buf[n-1]=='\t'))buf[--n]=0;
 if(n==0||buf[0]!='/')return;
 @autoreleasepool{
  NSString *appPath=[NSString stringWithUTF8String:buf];
  NSDictionary *info=[NSDictionary dictionaryWithContentsOfFile:[appPath stringByAppendingPathComponent:@"Info.plist"]];
  NSString *bundleId=[info[@"CFBundleIdentifier"] isKindOfClass:NSString.class]?info[@"CFBundleIdentifier"]:nil;
  if(!NSClassFromString(@"LSApplicationWorkspace")){
   dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices",RTLD_LAZY);
   dlopen("/System/Library/Frameworks/MobileCoreServices.framework/MobileCoreServices",RTLD_LAZY);
  }
  Class wsCls=NSClassFromString(@"LSApplicationWorkspace");
  Class pxCls=NSClassFromString(@"LSApplicationProxy");
  SEL defSel=sel_registerName("defaultWorkspace");
  SEL regUrlSel=sel_registerName("registerApplication:");
  SEL regDictSel=sel_registerName("registerApplicationDictionary:");
  SEL pxSel=sel_registerName("applicationProxyForIdentifier:");
  SEL urlSel=sel_registerName("bundleURL");
  id ws=(wsCls&&[wsCls respondsToSelector:defSel])?((id(*)(id,SEL))objc_msgSend)(wsCls,defSel):nil;
  BOOL okUrl=NO,okDict=NO;
  @try{
   if(ws&&[ws respondsToSelector:regUrlSel])
    okUrl=((BOOL(*)(id,SEL,id))objc_msgSend)(ws,regUrlSel,[NSURL fileURLWithPath:appPath]);
   if(!okUrl&&ws&&bundleId&&[ws respondsToSelector:regDictSel]){
    NSDictionary *rec=@{@"CFBundleIdentifier":bundleId,@"Path":appPath,@"ApplicationType":@"System"};
    okDict=((BOOL(*)(id,SEL,id))objc_msgSend)(ws,regDictSel,rec);
   }
  }@catch(NSException *e){
   metalLog("Pearl Metal: register-app exception %s: %s",e.name.UTF8String?:"?",e.reason.UTF8String?:"?");
  }
  NSString *resolved=nil;
  if(bundleId&&pxCls&&[pxCls respondsToSelector:pxSel]){
   id px=((id(*)(id,SEL,id))objc_msgSend)(pxCls,pxSel,bundleId);
   NSURL *u=(px&&[px respondsToSelector:urlSel])?((id(*)(id,SEL))objc_msgSend)(px,urlSel):nil;
   resolved=u.path;
  }
  if(okUrl||okDict)notify_post("com.apple.mobile.application_installed");
  metalLog("Pearl Metal: register-app path=%s id=%s uid=%u ws=%d url=%d dict=%d resolved=%s",
      buf,bundleId?bundleId.UTF8String:"?",(unsigned)geteuid(),ws!=nil,(int)okUrl,(int)okDict,
      resolved?resolved.UTF8String:"nil");
 }
}
static void *rebootWatch(void *){
 for(;;){
  sleep(1);
  if(access("/private/var/ngpu/debug/register-app",F_OK)==0)
   registerAppFromMarker("/private/var/ngpu/debug/register-app");
  if(access("/private/var/ngpu/debug/reboot",F_OK)==0){
   unlink("/private/var/ngpu/debug/reboot");
   metalLog("Pearl Metal: reboot marker, restarting");
   sync();
   reboot(RB_QUICK);
  }
 }
 return nullptr;
}
__attribute__((constructor)) static void startRebootWatch(void){
 const char *prog=getprogname();
 if(!prog||strcmp(prog,"backboardd")!=0)return;
 pthread_t thread;
 if(pthread_create(&thread,nullptr,rebootWatch,nullptr)==0)pthread_detach(thread);
}
/* Silence hot-path shadow-copy notes from the translator: emitting MALI_LOG
 * on every shadow copy floods the kernel console/USB-CDC inside Metal encode. */
extern "C" void drm_darwin_note(unsigned a,unsigned b,unsigned long long c){(void)a;(void)b;(void)c;}
static void missing(const char *klass,const char *selector){metalLog("Pearl Metal: missing %s %s",klass,selector);}
extern "C" void pearl_metal_install_coreimage_compat(void);
extern "C" void pearl_metal_coreimage_log(const char *line){metalLog("PearlCoreImage: %s",line);}
static const char *cacheDirectory(void){
 static NSString *path;
 if(!path){
  NSString *primary=[NSHomeDirectory() stringByAppendingPathComponent:@"Library/Caches/org.pearl.metal"];
  NSString *fallback=[NSTemporaryDirectory() stringByAppendingPathComponent:@"org.pearl.metal"];
  NSArray<NSString *> *candidates=@[primary,fallback];
  for(NSString *cand in candidates){
   NSError *error=nil;
   if([[NSFileManager defaultManager]createDirectoryAtPath:cand withIntermediateDirectories:YES attributes:@{NSFilePosixPermissions:@0700} error:&error]){
    struct stat st;const char *name=cand.fileSystemRepresentation;
    if(!lstat(name,&st)&&S_ISDIR(st.st_mode)&&st.st_uid==getuid()&&!access(name,W_OK)){
     path=cand;
     metalLog("Pearl Metal: cache directory %s",path.UTF8String?: "?");
     break;
    }
   }
  }
  if(!path){metalLog("Pearl Metal: cache directory unavailable");return NULL;}
 }
 struct stat st;const char *name=path.fileSystemRepresentation;
 return !lstat(name,&st)&&S_ISDIR(st.st_mode)&&st.st_uid==getuid()&&!access(name,W_OK)?name:NULL;
}
@interface _MTLDevice:NSObject
@end
@interface PearlMetalDevice:_MTLDevice
-(id)initWithAcceleratorPort:(unsigned)port;
@end
static void statusLog(const char *format,...) __attribute__((format(printf,1,2)));
static void statusLog(const char *format,...){
 char text[PEARL_METAL_LOG_BYTES];
 va_list args;va_start(args,format);vsnprintf(text,sizeof text,format,args);va_end(args);
 metalLog("PM[%d] %s",getpid(),text);
}
static void phaseLog(void *,const char *line){statusLog("%s",line);}
extern "C" uint64_t native_bridge_metal_timeline_head(void);
/* Preserve each runtime reason once: the telemetry's latest-warning slot is
 * overwritten, and sandboxed clients may not leave a readable shadow.log.
 * This uses the existing message table on the status thread, never a draw. */
static void logRuntimeMessageKinds(size_t *cursor)
{
 for(unsigned drained=0;drained<2 && *cursor<96;++drained){
  char text[2048]={};uint64_t count=0;
  const size_t full=native_bridge_metal_message_kind(*cursor,&count,text,sizeof(text));
  if(!full)break;
  text[sizeof(text)-1]=0;
  const size_t stored=strnlen(text,sizeof(text));
  statusLog("Pearl Metal kind: i=%u n=%llu full=%lu stored=%lu truncated=%u",
      (unsigned)*cursor,(unsigned long long)count,(unsigned long)full,
      (unsigned long)stored,full>stored);
  for(size_t at=0;at<stored;at+=128)
   statusLog("Pearl Metal kind: i=%u off=%u %.128s",
       (unsigned)*cursor,(unsigned)at,text+at);
  ++*cursor;
 }
}
static void *statusThread(void *){
 const char *process=getprogname()?:"?";
 const bool web=strcmp(process,"backboardd")!=0;
 statusLog("Pearl Metal telemetry process=%.48s period=5s limit=%s",process,web?"600s":"none");
 statusLog("Pearl Metal phase units=100us; latest 10 completed records per sample; gpu=0 may mean unavailable");
 uint64_t timelineCursor=0;size_t messageCursor=0;
 for(unsigned sample=0;!web || sample<120;++sample){
  @autoreleasepool{
  sleep(5);
  char text[512]={};
  native_bridge_metal_status(text,sizeof text);
  statusLog("Pearl Metal status: %.168s",text);
  // Existing frontend counters distinguish completion delay, waits, imported
  // resource lifetime and texture copies without adding work to the draw path.
  char telemetry[8192]={};
  native_bridge_metal_telemetry(telemetry,sizeof telemetry);
  {struct rusage ru={};struct mach_task_basic_info bi={};mach_msg_type_number_t bn=MACH_TASK_BASIC_INFO_COUNT;
   unsigned long long rss=0,vs=0,resident=0,cpu=0;
   if(getrusage(RUSAGE_SELF,&ru)==0){rss=(unsigned long long)ru.ru_maxrss;
    cpu=(unsigned long long)ru.ru_utime.tv_sec*1000000ULL+ru.ru_utime.tv_usec+
        (unsigned long long)ru.ru_stime.tv_sec*1000000ULL+ru.ru_stime.tv_usec;}
   if(task_info(mach_task_self(),MACH_TASK_BASIC_INFO,(task_info_t)&bi,&bn)==KERN_SUCCESS){
    vs=(unsigned long long)bi.virtual_size;resident=(unsigned long long)bi.resident_size;}
   statusLog("Pearl Metal sample process=%.32s uptime_ms=%llu cpu_us=%llu rss=%lluMiB peak=%lluMiB vsize=%lluMiB",
    process,(unsigned long long)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW)/1000000),cpu,resident>>20,rss>>20,vs>>20);}
  unsigned lines=0;
  for(char *line=telemetry;*line && lines<16;){
   char *end=strchr(line,'\n');if(end)*end=0;
   if((line[1]==' ' && strchr("GJNVLWMF",line[0])) || !strncmp(line,"Wb ",3)){
    statusLog("Pearl Metal detail: %.158s",line);++lines;
   }
   if(!end)break;
   line=end+1;
  }
  logRuntimeMessageKinds(&messageCursor);
  pearl_metal_phase_recent(&timelineCursor,native_bridge_metal_timeline_head(),
      native_bridge_metal_timeline,phaseLog,NULL);
  }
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

static int inDeviceClearTest(id<MTLDevice> device);

@implementation PearlMetalDevice
-(id)initWithAcceleratorPort:(unsigned)port{
 self=[super init];
 const char *process=getprogname();
 if(!self||!port||!process)return nil;
 const bool compositor=!strcmp(process,"backboardd");
 bool byName=pearl_metal_client_allowed(process)!=0;
 char execPath[1024]={};uint32_t execSize=sizeof(execPath);
 bool byPath=(!byName && _NSGetExecutablePath(execPath,&execSize)==0 &&
     pearl_metal_path_allowed(execPath)!=0);
 bool allowed=byName || byPath;
 if(!allowed&&!strcmp(process,"mediaserverd")){
  char bargs[2048]={};size_t blen=sizeof(bargs)-1;char val[16]={};
  if(sysctlbyname("kern.bootargs",bargs,&blen,NULL,0)==0&&
     pearl_metal_boot_option(bargs,"mali-mediaserverd",val,sizeof(val))&&!strcmp(val,"1"))
   allowed=true;
 }
 if(!allowed)return nil;
 if(byPath)metalLog("Pearl Metal: auto-allowed app %s (%s)",process,execPath);
 static id device;static BOOL attempted;
 @synchronized([PearlMetalDevice class]){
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
  logDynamicImageMaps();
  metalLog("Pearl Metal: %s device=%s OS=%s",process,device?"ready":"unavailable",NSProcessInfo.processInfo.operatingSystemVersionString.UTF8String);
  if(device&&compositor&&access("/private/var/ngpu/debug/clear-test",F_OK)==0){
   int clearResult=inDeviceClearTest(device);
   metalLog("Pearl Metal in-device clear result=%d",clearResult);
  }
  const bool webTelemetry=!strcmp(process,"com.apple.WebKit.GPU")||
      !strcmp(process,"com.apple.WebKit.WebContent")||!strcmp(process,"MobileSafari");
  if(device&&(compositor||webTelemetry)){
   static bool statusStarted;
   if(!statusStarted){statusStarted=true;pthread_t thread;if(!pthread_create(&thread,NULL,statusThread,NULL))pthread_detach(thread);}
  }
  return device;
 }
}
@end
static void selftestMark(uint32_t stage){metalLog("Pearl Metal selftest stage=%x",stage);}

static int hostAlphaSelftest(id<MTLDevice> device);
#include "probe-tests.h"

static int hostAlphaSelftest(id<MTLDevice> device)
{
    const NSUInteger width = 128, height = 54, row = 192, offset = 64;
    const NSUInteger page = (NSUInteger)getpagesize();
    const NSUInteger bytes = ((offset + row * height + page - 1) / page) * page;
    void *memory = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (memory == MAP_FAILED) return 6;
    id<MTLBuffer> source = [device newBufferWithBytesNoCopy:memory length:bytes
        options:MTLResourceStorageModeShared deallocator:^(void *address, NSUInteger size) {
            munmap(address, size);
        }];
    if (!source) {
        munmap(memory, bytes);
        return 6;
    }
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatA8Unorm
        width:width height:height mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> texture = [source newTextureWithDescriptor:desc offset:offset bytesPerRow:row];
    id<MTLBuffer> readback = [device newBufferWithLength:width * height options:MTLResourceStorageModeShared];
    id<MTLCommandQueue> queue = [device newCommandQueue];
    if (!texture || !readback.contents || !queue) return 7;

    uint8_t *pixels = static_cast<uint8_t *>(memory) + offset;
    for (unsigned pass = 0; pass < 3; ++pass) {
        memset(readback.contents, 0xaa, width * height);
        sys_dcache_flush(readback.contents, width * height);
        id<MTLCommandBuffer> command = [queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [command blitCommandEncoder];
        if (!blit) return 7;
        [blit copyFromTexture:texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
            sourceSize:MTLSizeMake(width, height, 1) toBuffer:readback destinationOffset:0
            destinationBytesPerRow:width destinationBytesPerImage:width * height];
        [blit endEncoding];
        // Same import on each pass, with host stores made after encoding.
        for (NSUInteger y = 0; y < height; ++y)
            memset(pixels + y * row, (int)(37 * pass + y + 1), width);
        if (!pearlProbeComplete(command, "host-alpha")) return 8;
        sys_dcache_flush(readback.contents, width * height);
        const uint8_t *result = static_cast<const uint8_t *>(readback.contents);
        for (NSUInteger y = 0; y < height; ++y)
            if (memcmp(result + y * width, pixels + y * row, width)) {
                metalLog("Pearl Metal probe: stage=host-alpha pass=%u row=%lu expected=%u actual=%u",
                    pass, (unsigned long)y, pixels[y * row], result[y * width]);
                return 9;
            }
    }
    return 0;
}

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
  if (!verdict) {
   verdict = hostAlphaSelftest(device);
   metalLog("Pearl Metal ObjC no-copy A8 selftest: three updates result=%d",verdict);
  }
 }@catch(NSException *error){if (!verdict) verdict=10;metalLog("Pearl Metal ObjC selftest exception %s",error.name.UTF8String);}
 CFRelease(surface);return verdict;
}}
