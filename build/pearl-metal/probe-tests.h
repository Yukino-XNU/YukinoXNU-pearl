// SPDX-License-Identifier: MIT
#pragma once
#include "probe-check.h"
#include <dispatch/dispatch.h>
extern "C" void sys_dcache_flush(void *,size_t);

// A timed-out submission keeps its resources alive until process exit.
static bool pearlProbeTimedOut;
static id<MTLCommandBuffer> pearlProbePendingCommand;
static bool pearlProbeComplete(id<MTLCommandBuffer> command,const char *stage){
 if(!command)return false;
 dispatch_semaphore_t finished=dispatch_semaphore_create(0);
 [command commit];
 // Runtime status can become Completed before frontend cache maintenance ends.
 // Wait for the full frontend handover, with a bounded wait on this thread.
 dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT,0),^{
  [command waitUntilCompleted];dispatch_semaphore_signal(finished);
 });
 if(dispatch_semaphore_wait(finished,dispatch_time(DISPATCH_TIME_NOW,2*NSEC_PER_SEC))==0){
  if(command.status==MTLCommandBufferStatusCompleted)return true;
  metalLog("Pearl Metal probe: stage=%s status=%lu error=%s",stage,
   (unsigned long)command.status,command.error.localizedDescription.UTF8String?:"?");
  return false;
 }
 pearlProbePendingCommand=command;pearlProbeTimedOut=true;
 metalLog("Pearl Metal probe: stage=%s timeout status=%lu",stage,(unsigned long)command.status);
 return false;
}

static unsigned pearlProbeBuffers(id<MTLDevice> device,unsigned *skipped,bool cacheMaintenance){
 const NSUInteger count=65536,bytes=count+256;
 id<MTLBuffer> source=[device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
 id<MTLBuffer> target=[device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
 id<MTLCommandQueue> queue=[device newCommandQueue];
 if(!source.contents||!target.contents||!queue){
  metalLog("Pearl Metal probe: stage=buffer allocation failed");return 3;
 }
 memset(source.contents,0xaa,bytes);memset(target.contents,0xaa,bytes);
 unsigned failed=0;
 for(unsigned pass=0;pass<2;++pass){
  if(pearlProbeTimedOut){*skipped|=1U<<pass;continue;}
  const char *stage=cacheMaintenance?(pass?"buffer-cache-copy":"buffer-cache-fill"):(pass?"buffer-copy":"buffer-fill");
  id<MTLCommandBuffer> command=[queue commandBuffer];
  id<MTLBlitCommandEncoder> encoder=[command blitCommandEncoder];
  if(!encoder){metalLog("Pearl Metal probe: stage=%s encoder=0",stage);failed|=1U<<pass;continue;}
  if(pass)[encoder copyFromBuffer:source sourceOffset:64 toBuffer:target destinationOffset:128 size:count];
  else [encoder fillBuffer:source range:NSMakeRange(64,count) value:0x5a];
  [encoder endEncoding];
  if(cacheMaintenance){sys_dcache_flush(source.contents,bytes);sys_dcache_flush(target.contents,bytes);}
  bool completed=pearlProbeComplete(command,stage);
  id<MTLBuffer> buffer=pass?target:source;size_t offset=pass?128:64;
  PearlMetalProbeCheck check={};size_t guard=SIZE_MAX;
  const void *memory=completed?buffer.contents:NULL;
  if(memory){
   if(cacheMaintenance)sys_dcache_flush((void *)memory,bytes);
   check=pearl_metal_probe_check((const unsigned char *)memory+offset,count,count,count/4,1,0x5a5a5a5aU);
   guard=pearl_metal_probe_guard(memory,bytes,offset,count);
  }
  bool ok=completed&&check.valid&&!check.wrong&&!guard;
  metalLog("Pearl Metal probe: stage=%s ok=%d status=%lu expected=%#x first=%#x mid=%#x wrong=%lu poison=%lu zero=%lu guard=%lu",
   stage,ok,(unsigned long)command.status,0x5a5a5a5aU,check.first,check.middle,
   (unsigned long)check.wrong,(unsigned long)check.poison,(unsigned long)check.zero,(unsigned long)guard);
  if(!ok)failed|=1U<<pass;
 }
 return failed;
}

static id<MTLRenderPipelineState> pearlProbePipeline(id<MTLDevice> device){
 static NSString *const msl=@"#include <metal_stdlib>\nusing namespace metal;\n"
  "vertex float4 vmain(uint vid [[vertex_id]]) { float2 p=float2((vid<<1)&2, vid&2); return float4(p*2.0-1.0,0.0,1.0); }\n"
  "fragment float4 fmain() { return float4(0.0,1.0,0.0,1.0); }\n";
 MTLCompileOptions *options=[MTLCompileOptions new];options.languageVersion=MTLLanguageVersion3_0;
 NSError *libError=nil,*psoError=nil;
 id<MTLLibrary> library=[device newLibraryWithSource:msl options:options error:&libError];
 MTLRenderPipelineDescriptor *desc=[MTLRenderPipelineDescriptor new];
 desc.vertexFunction=[library newFunctionWithName:@"vmain"];
 desc.fragmentFunction=[library newFunctionWithName:@"fmain"];
 desc.colorAttachments[0].pixelFormat=MTLPixelFormatBGRA8Unorm;
 id<MTLRenderPipelineState> state=nil;
 if(desc.vertexFunction&&desc.fragmentFunction)state=[device newRenderPipelineStateWithDescriptor:desc error:&psoError];
 metalLog("Pearl Metal probe: stage=pipeline lib=%d pso=%d error=%s",library!=nil,state!=nil,
  (libError?:psoError).localizedDescription.UTF8String?:"none");
 return state;
}

static bool pearlProbeTexture(id<MTLDevice> device,id<MTLRenderPipelineState> pipeline,
 bool imported,bool draw,bool readbackControl){
 const char *stage=imported?(draw?"surface-draw":"surface-clear"):(draw?"private-draw":"private-clear");
 const uint32_t expected=draw?0xff00ff00U:0xffff0000U;
 if(draw&&!pipeline){metalLog("Pearl Metal probe: stage=%s pipeline=0",stage);return false;}
 IOSurfaceRef surface=NULL;
 if(imported){
  surface=IOSurfaceCreate((__bridge CFDictionaryRef)@{
   (__bridge NSString *)kIOSurfaceWidth:@64,(__bridge NSString *)kIOSurfaceHeight:@64,
   (__bridge NSString *)kIOSurfaceBytesPerElement:@4,(__bridge NSString *)kIOSurfaceBytesPerRow:@256,
   (__bridge NSString *)kIOSurfaceAllocSize:@16384,(__bridge NSString *)kIOSurfacePixelFormat:@(0x42475241U)});
  if(!surface){metalLog("Pearl Metal probe: stage=%s surface=0",stage);return false;}
 }
 MTLTextureDescriptor *desc=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64 height:64 mipmapped:NO];
 desc.storageMode=imported?MTLStorageModeShared:MTLStorageModePrivate;
 desc.usage=MTLTextureUsageRenderTarget;
 id<MTLTexture> texture=imported?[device newTextureWithDescriptor:desc iosurface:surface plane:0]:[device newTextureWithDescriptor:desc];
 id<MTLBuffer> readback=[device newBufferWithLength:16384 options:MTLResourceStorageModeShared];
 id<MTLCommandQueue> queue=[device newCommandQueue];
 id<MTLCommandBuffer> command=[queue commandBuffer];
 bool ok=false;
 if(texture&&readback.contents&&command){
  memset(readback.contents,0xaa,16384);
  sys_dcache_flush(readback.contents,16384);
  if(surface)sys_dcache_flush(IOSurfaceGetBaseAddress(surface),IOSurfaceGetAllocSize(surface));
  MTLRenderPassDescriptor *pass=[MTLRenderPassDescriptor renderPassDescriptor];
  pass.colorAttachments[0].texture=texture;
  pass.colorAttachments[0].loadAction=MTLLoadActionClear;
  pass.colorAttachments[0].storeAction=MTLStoreActionStore;
  pass.colorAttachments[0].clearColor=MTLClearColorMake(1,0,0,1);
  id<MTLRenderCommandEncoder> encoder=[command renderCommandEncoderWithDescriptor:pass];
  if(encoder){
   if(draw){
    [encoder setRenderPipelineState:pipeline];
    MTLViewport viewport={0,0,64,64,0,1};[encoder setViewport:viewport];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
   }
   [encoder endEncoding];
   // This same-command-buffer readback still exercises runtime shadow sync.
   id<MTLBlitCommandEncoder> blit=[command blitCommandEncoder];
   if(blit){
    [blit copyFromTexture:texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
     sourceSize:MTLSizeMake(64,64,1) toBuffer:readback destinationOffset:0
     destinationBytesPerRow:256 destinationBytesPerImage:16384];
    [blit endEncoding];
    bool completed=pearlProbeComplete(command,stage);
    PearlMetalProbeCheck gpu={},cpu={};bool cpuOK=!imported;
    if(completed){
     sys_dcache_flush(readback.contents,16384);
     gpu=pearl_metal_probe_check(readback.contents,16384,256,64,64,expected);
     if(surface){
      uint32_t seed=0;IOReturn lock=IOSurfaceLock(surface,kIOSurfaceLockReadOnly,&seed);
      if(!lock){
       sys_dcache_flush(IOSurfaceGetBaseAddress(surface),IOSurfaceGetAllocSize(surface));
       cpu=pearl_metal_probe_check(IOSurfaceGetBaseAddress(surface),IOSurfaceGetAllocSize(surface),
        IOSurfaceGetBytesPerRow(surface),64,64,expected);
       cpuOK=cpu.valid&&!cpu.wrong;
       if(IOSurfaceUnlock(surface,kIOSurfaceLockReadOnly,&seed))cpuOK=false;
      }
     }
    }
    ok=completed&&gpu.valid&&!gpu.wrong&&cpuOK;
    metalLog("Pearl Metal probe: stage=%s ok=%d status=%lu expected=%#x readback_control=%d cache=1",
     stage,ok,(unsigned long)command.status,expected,readbackControl);
    metalLog("Pearl Metal probe: stage=%s readback valid=%d first=%#x mid=%#x wrong=%lu poison=%lu zero=%lu",
     stage,gpu.valid,gpu.first,gpu.middle,(unsigned long)gpu.wrong,(unsigned long)gpu.poison,(unsigned long)gpu.zero);
    if(imported)metalLog("Pearl Metal probe: stage=%s cpu valid=%d first=%#x mid=%#x wrong=%lu",
     stage,cpu.valid,cpu.first,cpu.middle,(unsigned long)cpu.wrong);
   }else metalLog("Pearl Metal probe: stage=%s blit=0",stage);
  }else metalLog("Pearl Metal probe: stage=%s encoder=0",stage);
 }else metalLog("Pearl Metal probe: stage=%s texture=%d readback=%d command=%d",
  stage,texture!=nil,readback.contents!=NULL,command!=nil);
 if(surface)CFRelease(surface);
 return ok;
}

// All stages share backboardd's existing device. A skipped stage never passes.
static int inDeviceClearTest(id<MTLDevice> device){
 pearlProbeTimedOut=false;
 metalLog("Pearl Metal probe: version=3 bits=fill:1 copy:2 private-clear:4 private-draw:8 surface-clear:16 surface-draw:32 host-alpha:64 cache-fill:128 cache-copy:256");
 unsigned skipped=0,failed=pearlProbeBuffers(device,&skipped,false),cacheSkipped=0,cacheFailed=0;
 if(pearlProbeTimedOut)cacheSkipped=3;
 else cacheFailed=pearlProbeBuffers(device,&cacheSkipped,true);
 failed|=cacheFailed<<7;skipped|=cacheSkipped<<7;
 bool readbackControl=cacheFailed==0&&cacheSkipped==0;
 id<MTLRenderPipelineState> pipeline=nil;
 if(!pearlProbeTimedOut)pipeline=pearlProbePipeline(device);
 for(unsigned stage=0;stage<4;++stage){
  unsigned bit=4U<<stage;
  if(pearlProbeTimedOut){skipped|=bit;continue;}
  if(!pearlProbeTexture(device,pipeline,stage>=2,(stage&1)!=0,readbackControl))failed|=bit;
 }
 if(pearlProbeTimedOut)skipped|=64;
 else {
  int alpha=hostAlphaSelftest(device);
  metalLog("Pearl Metal probe: stage=host-alpha result=%d readback_control=%d",alpha,readbackControl);
  if(alpha)failed|=64;
 }
 metalLog("Pearl Metal probe: version=3 failed=%#x skipped=%#x timeout=%d",failed,skipped,pearlProbeTimedOut);
 return (int)(failed|skipped);
}
