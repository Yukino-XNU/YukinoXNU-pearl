// SPDX-License-Identifier: MIT
// iOS 16 Core Image requests the private pipeline-library overload. Its
// pipeline library is a compilation cache; preserve the real frontend's
// function specialization and errors when that cache is unavailable.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <string.h>
#include <stdio.h>
#include <CommonCrypto/CommonDigest.h>
#include "FunctionList.h"
#include "CoreImageFunctions.h"

@interface NBLibrary : NSObject
@property(nonatomic,readonly) const uint8_t *bytes;
@property(nonatomic,readonly) size_t length;
- (id<MTLFunction>)newFunctionWithName:(NSString *)name;
- (NSArray *)externFunctionNames;
- (id<MTLFunction>)newFunctionWithName:(NSString *)name
                       constantValues:(MTLFunctionConstantValues *)values
                                error:(NSError **)error;
@end

static int collectExtern(void *context,const unsigned char *name,size_t length,unsigned type)
{
    if(type!=5)return 0;
    NSMutableArray *names=(__bridge NSMutableArray *)context;
    NSString *text=[[NSString alloc]initWithBytes:name length:length encoding:NSUTF8StringEncoding];
    if(!text)return -1;[names addObject:text];return 0;
}
static id externNames(id receiver,SEL selector)
{
    (void)selector;NBLibrary *library=(NBLibrary *)receiver;
    NSMutableArray *names=[NSMutableArray array];
    if(pearl_metal_functions(library.bytes,library.length,collectExtern,(__bridge void *)names))return nil;
    return names;
}
static id externFunction(id receiver,SEL selector,NSString *name) NS_RETURNS_RETAINED;
static id externFunction(id receiver,SEL selector,NSString *name)
{
    (void)selector;
    if(!name||![(NSArray *)externNames(receiver,@selector(externFunctionNames))containsObject:name])return nil;
    id<MTLFunction> function=[(NBLibrary *)receiver newFunctionWithName:name];
    // iOS16's _MTLLibrary newExternFunctionWithName requires type4; the
    // frontend's CI wrapper refers to that exact extern's retained bitcode.
    return function&&function.functionType==(MTLFunctionType)4?function:nil;
}

extern "C" void pearl_metal_coreimage_log(const char *);
extern "C" id objc_retain(id);
static void pearl_metal_coreimage_log_diagnostic(const char *what,const char *name,const void *ptr)
{
    char line[192];
    snprintf(line,sizeof(line),"%s %.96s ptr=%p",what,name?name:"(nil)",ptr);
    pearl_metal_coreimage_log(line);
}

// This OS's Core Image selects 10-bit extended-range color attachments in the
// new Metal numbering (V5 diagnostics: wallpaper pipelines refused at Color(0)
// format=540).  Our runtime implements BGRA8; map the XR family onto it
// consistently for textures AND pipeline color attachments so both sides of
// every render agree.  SDR wallpaper content loses only the >8-bit range.
static MTLPixelFormat pearlRemapPixelFormat(MTLPixelFormat format) {
    switch((unsigned long)format){
    case 540: case 552: return MTLPixelFormatBGRA8Unorm;       // BGRA10_XR
    case 541: case 553: return MTLPixelFormatBGRA8Unorm_sRGB;  // BGRA10_XR sRGB
    case 542: case 554: return MTLPixelFormatBGRA8Unorm;       // BGR10_XR (no alpha; opaque wallpaper)
    case 543: case 555: return MTLPixelFormatBGRA8Unorm_sRGB;  // BGR10_XR sRGB
    case 544: return MTLPixelFormatBGRA8Unorm;                 // new-numbering XR variant (V6c evidence)
    default: return format;
    }
}

static IMP originalRenderPipeline,originalFunctionForward;
static IMP originalNewTexture,originalNewTextureSurface;

static id remapTexture(id receiver,SEL selector,MTLTextureDescriptor *descriptor) NS_RETURNS_RETAINED;
static id remapTexture(id receiver,SEL selector,MTLTextureDescriptor *descriptor)
{
    MTLPixelFormat m=pearlRemapPixelFormat(descriptor.pixelFormat);
    static unsigned remapped;
    if(m!=descriptor.pixelFormat&&__atomic_fetch_add(&remapped,1,__ATOMIC_RELAXED)<32){
        char line[160];
        snprintf(line,sizeof(line),"v6: texture %lu -> %lu",
            (unsigned long)descriptor.pixelFormat,(unsigned long)m);
        pearl_metal_coreimage_log(line);
    }
    descriptor.pixelFormat=m;
    typedef id (*Call)(id,SEL,MTLTextureDescriptor *) NS_RETURNS_RETAINED;
    return ((Call)originalNewTexture)(receiver,selector,descriptor);
}

static id remapTextureSurface(id receiver,SEL selector,MTLTextureDescriptor *descriptor,
    IOSurfaceRef surface,NSUInteger plane) NS_RETURNS_RETAINED;
static id remapTextureSurface(id receiver,SEL selector,MTLTextureDescriptor *descriptor,
    IOSurfaceRef surface,NSUInteger plane)
{
    MTLPixelFormat m=pearlRemapPixelFormat(descriptor.pixelFormat);
    static unsigned remapped;
    if(m!=descriptor.pixelFormat&&__atomic_fetch_add(&remapped,1,__ATOMIC_RELAXED)<32){
        char line[160];
        snprintf(line,sizeof(line),"v6: surface texture %lu -> %lu iosurface=%d",
            (unsigned long)descriptor.pixelFormat,(unsigned long)m,surface?1:0);
        pearl_metal_coreimage_log(line);
    }
    descriptor.pixelFormat=m;
    typedef id (*Call)(id,SEL,MTLTextureDescriptor *,IOSurfaceRef,NSUInteger) NS_RETURNS_RETAINED;
    return ((Call)originalNewTextureSurface)(receiver,selector,descriptor,surface,plane);
}

// Observe refusals without changing descriptors, reflection or error behavior.
// NBDeviceMethods is copied to the dynamic device class during open.
static id diagnosticRenderPipeline(id receiver,SEL selector,MTLRenderPipelineDescriptor *descriptor,
    MTLPipelineOption options,MTLAutoreleasedRenderPipelineReflection *reflection,NSError **error) NS_RETURNS_RETAINED;
static id diagnosticRenderPipeline(id receiver,SEL selector,MTLRenderPipelineDescriptor *descriptor,
    MTLPipelineOption options,MTLAutoreleasedRenderPipelineReflection *reflection,NSError **error)
{
    static unsigned remapped;
    for(unsigned i=0;i<8;++i){
        MTLRenderPipelineColorAttachmentDescriptor *a=descriptor.colorAttachments[i];
        if(!a)continue;
        MTLPixelFormat m=pearlRemapPixelFormat(a.pixelFormat);
        if(m!=a.pixelFormat&&__atomic_fetch_add(&remapped,1,__ATOMIC_RELAXED)<32){
            char line[128];
            snprintf(line,sizeof(line),"v6: pipeline color[%u] %lu -> %lu",
                i,(unsigned long)a.pixelFormat,(unsigned long)m);
            pearl_metal_coreimage_log(line);
        }
        a.pixelFormat=m;
    }
    typedef id (*Call)(id,SEL,MTLRenderPipelineDescriptor *,MTLPipelineOption,
        MTLAutoreleasedRenderPipelineReflection *,NSError **) NS_RETURNS_RETAINED;
    id result=((Call)originalRenderPipeline)(receiver,selector,descriptor,options,reflection,error);
    static unsigned reports;
    if(!result&&__atomic_fetch_add(&reports,1,__ATOMIC_RELAXED)<16){
        char line[220];
        snprintf(line,sizeof(line),"v5: pipeline refused vertex=%.64s fragment=%.64s samples=%lu depth=%lu stencil=%lu",
            descriptor.vertexFunction.name.UTF8String?:"(nil)",descriptor.fragmentFunction.name.UTF8String?:"(nil)",
            (unsigned long)descriptor.sampleCount,(unsigned long)descriptor.depthAttachmentPixelFormat,
            (unsigned long)descriptor.stencilAttachmentPixelFormat);
        pearl_metal_coreimage_log(line);
        for(unsigned i=0;i<8;++i){
            MTLRenderPipelineColorAttachmentDescriptor *a=descriptor.colorAttachments[i];
            if(a.pixelFormat==MTLPixelFormatInvalid)continue;
            snprintf(line,sizeof(line),"v5: color[%u] format=%lu mask=%lu blend=%d rgb=%lu,%lu,%lu alpha=%lu,%lu,%lu",
                i,(unsigned long)a.pixelFormat,(unsigned long)a.writeMask,(int)a.blendingEnabled,
                (unsigned long)a.sourceRGBBlendFactor,(unsigned long)a.destinationRGBBlendFactor,
                (unsigned long)a.rgbBlendOperation,(unsigned long)a.sourceAlphaBlendFactor,
                (unsigned long)a.destinationAlphaBlendFactor,(unsigned long)a.alphaBlendOperation);
            pearl_metal_coreimage_log(line);
        }
    }
    return result;
}

static void diagnosticFunctionForward(id receiver,SEL selector,NSInvocation *invocation)
{
    SEL requested=invocation.selector;
    static unsigned reports;
    if((requested==sel_registerName("returnType")||requested==sel_registerName("arguments"))&&
        __atomic_fetch_add(&reports,1,__ATOMIC_RELAXED)<16){
        char line[220];
        id<MTLFunction> function=(id<MTLFunction>)receiver;
        snprintf(line,sizeof(line),"v5: reflection missing function=%.96s type=%lu selector=%s",
            function.name.UTF8String?:"(nil)",(unsigned long)function.functionType,sel_getName(requested));
        pearl_metal_coreimage_log(line);
        NSArray<NSNumber *> *frames=NSThread.callStackReturnAddresses;
        for(NSUInteger i=0;i<frames.count&&i<10;i+=3){
            int n=snprintf(line,sizeof(line),"v5: reflection caller[%lu]",(unsigned long)i);
            for(NSUInteger j=i;j<frames.count&&j<i+3&&j<10;++j)
                n+=snprintf(line+n,sizeof(line)-(size_t)n," 0x%llx",frames[j].unsignedLongLongValue);
            pearl_metal_coreimage_log(line);
        }
    }
    ((void (*)(id,SEL,NSInvocation *))originalFunctionForward)(receiver,selector,invocation);
}

static MTLDataType pearlDataType(const char *type)
{
    if(!type)return MTLDataTypeNone;
    if(!strcmp(type,"float"))return MTLDataTypeFloat;
    if(!strcmp(type,"float2"))return MTLDataTypeFloat2;
    if(!strcmp(type,"float3"))return MTLDataTypeFloat3;
    if(!strcmp(type,"float4"))return MTLDataTypeFloat4;
    if(!strcmp(type,"half"))return MTLDataTypeHalf;
    if(!strcmp(type,"half2"))return MTLDataTypeHalf2;
    if(!strcmp(type,"half3"))return MTLDataTypeHalf3;
    if(!strcmp(type,"half4"))return MTLDataTypeHalf4;
    if(!strcmp(type,"bool"))return MTLDataTypeBool;
    return MTLDataTypeNone;
}
@interface PearlCIType : NSObject
@property(nonatomic,assign) MTLDataType dataType;
@end
@implementation PearlCIType
@end
static id ciTypeObject(MTLDataType value)
{
    static PearlCIType *cache[64];
    if((NSUInteger)value<64){
        if(!cache[value]){PearlCIType *type=[PearlCIType new];type.dataType=value;cache[value]=type;}
        return cache[value];
    }
    PearlCIType *type=[PearlCIType new];type.dataType=value;return type;
}
static id ciReturnType(id self,SEL selector)
{
    (void)selector;
    NSString *name=[(id<MTLFunction>)self name];
    const char *type=pearl_ci_function_return(name.UTF8String);
    MTLDataType value=pearlDataType(type);
    /* PortraitFilters' _pf_* kernels are precompiled separately from the
     * ci_stdlib air.ci table.  They are color kernels; a missing type must not
     * become MTLDataTypeNone or CI::MetalKernel dereferences a null signature. */
    if(value==MTLDataTypeNone&&name&&![name hasPrefix:@"_pf_"])value=MTLDataTypeNone;
    else if(value==MTLDataTypeNone)value=MTLDataTypeFloat4;
    static unsigned reports;
    if(__atomic_fetch_add(&reports,1,__ATOMIC_RELAXED)<24){
        char line[192];
        snprintf(line,sizeof(line),"v7: returnType %.96s type=%s value=%lu object=%u",
            name.UTF8String?:"(nil)",type?type:"(missing)",(unsigned long)value,
            name&&([name hasPrefix:@"_pf_"]||[name hasPrefix:@"_ci_"]||[name hasPrefix:@"fragment"]));
        pearl_metal_coreimage_log(line);
    }
    return ciTypeObject(value);
}
static NSArray *ciArguments(id self,SEL selector)
{
    (void)selector;
    static unsigned reports;
    if(__atomic_fetch_add(&reports,1,__ATOMIC_RELAXED)<24){
        NSString *name=[(id<MTLFunction>)self name];
        char line[160];
        snprintf(line,sizeof(line),"v7: arguments %.96s empty-table",name.UTF8String?:"(nil)");
        pearl_metal_coreimage_log(line);
    }
    return @[];
}
/* CI::MetalKernel reads the 32-byte [MTLFunction bitCodeHash] result
 * unconditionally.  The frontend's NBFunction caches an NSData digest, but the
 * object that reaches CoreImage can return NULL (precompiled visible kernels).
 * Give every function a stable non-null digest keyed by its name. */
static const void *ciBitCodeHash(id self,SEL selector)
{
    (void)selector;
    static NSMutableDictionary<NSString *,NSData *> *hashes;
    NSString *name=[(id<MTLFunction>)self name] ?: @"";
    @synchronized([self class]) {
        if(!hashes)hashes=[NSMutableDictionary dictionary];
        NSData *digest=hashes[name];
        if(!digest){
            unsigned char bytes[32]={0};
            const char *text=name.UTF8String ?: "";
            CC_SHA256(text,(CC_LONG)strlen(text),bytes);
            digest=[NSData dataWithBytes:bytes length:sizeof(bytes)];
            if(digest)hashes[name]=digest;
        }
        static unsigned logs;
        if(__atomic_fetch_add(&logs,1,__ATOMIC_RELAXED)<16)
            pearl_metal_coreimage_log_diagnostic("v9: bitCodeHash",name.UTF8String,digest.bytes);
        return digest.bytes;
    }
}
static void ciRememberFunction(NSString *name,id function);
static id ciRecallFunction(NSString *name);
static void ciInstallBitCodeHash(id function,NSString *name,const char *tag)
{
    if(!function)return;
    Class cls=object_getClass(function);
    BOOL added=class_addMethod(cls,sel_registerName("bitCodeHash"),(IMP)ciBitCodeHash,"^v16@0:8");
    if(!added){
        Method existing=class_getInstanceMethod(cls,sel_registerName("bitCodeHash"));
        if(existing)method_setImplementation(existing,(IMP)ciBitCodeHash);
    }
    static unsigned logs;
    if(__atomic_fetch_add(&logs,1,__ATOMIC_RELAXED)<24){
        char line[224];
        snprintf(line,sizeof(line),"%s %.80s class=%s hash-add=%u",
            tag,name.UTF8String?:"(nil)",class_getName(cls),added);
        pearl_metal_coreimage_log(line);
    }
}
static IMP ciKernelFunctionOriginal;
static id ciKernelFunctionHook(id self,SEL selector,NSString *name)
{
    id function=((id(*)(id,SEL,NSString *))ciKernelFunctionOriginal)(self,selector,name);
    ciInstallBitCodeHash(function,name,"v9: CIKernelLibrary function");
    ciRememberFunction(name,function);
    return function;
}
/* CI::MetalKernel::function() calls the MTLLibrary-style accessor directly on
 * CIKernelLibrary.  When that path returns nil CoreImage still sends
 * bitCodeHash to the nil function and dereferences the zero result
 * (MetalKernel+0xac, FAR=0).  The sibling functionWithName: resolves the same
 * kernel through the extern/function list, so use it as a guarded fallback. */
/* CI::MetalKernel::function() calls the raw MTLLibrary accessor.  When the
 * CI kernel library cannot materialize a runtime handle, the frontend returns
 * nil and CoreImage still sends bitCodeHash to it.  A handle-less NBFunction
 * keeps the reflection path alive; pipeline creation then fails normally. */
/* functionWithName: resolves the same precompiled kernel through the extern
 * list and keeps its real library/bitcode.  Cache that object so the
 * specialized path does not have to invent one from a library that did not
 * produce it. */
static NSMutableDictionary<NSString *,id> *ciFunctions;
static void ciRememberFunction(NSString *name,id function)
{
    if(!name||!function)return;
    @synchronized([NBLibrary class]){
        if(!ciFunctions)ciFunctions=[NSMutableDictionary dictionary];
        ciFunctions[name]=function;
    }
}
static id ciRecallFunction(NSString *name)
{
    if(!name)return nil;
    @synchronized([NBLibrary class]){return ciFunctions[name];}
}
static id ciPlaceholderFunction(id library,NSString *name,
    MTLFunctionConstantValues *values,const char *tag)
{
    NBLibrary *object=(NBLibrary *)library;
    const uint8_t *bytes=object.bytes;size_t length=object.length;
    BOOL ci=bytes&&length>10&&!memcmp(bytes,"MTLB",4)&&bytes[10]==1;
    /* PortraitFilters kernels are precompiled separately and this library is
     * not file_type 1 (V17 log: ci=0), so the name family is the reliable
     * signal that CoreImage expects a function object, not nil. */
    BOOL namedCI=name&&([name hasPrefix:@"_pf_"]||[name hasPrefix:@"_ci_"]||
        [name hasPrefix:@"fragment"]);
    id cached=ciRecallFunction(name);
    if(cached){
        static unsigned cachedLogs;
        if(__atomic_fetch_add(&cachedLogs,1,__ATOMIC_RELAXED)<16){
            char line[192];
            snprintf(line,sizeof(line),"%s %.80s cached=ready class=%s",tag,
                name.UTF8String?:"(nil)",class_getName(object_getClass(cached)));
            pearl_metal_coreimage_log(line);
        }
        return objc_retain(cached);
    }
    id placeholder=nil;
    if(name&&(ci||namedCI)){
        Class cls=objc_getClass("NBFunction");
        if(cls){
            placeholder=[cls new];
            @try{
                [placeholder setValue:name forKey:@"name"];
                [placeholder setValue:@((unsigned)4) forKey:@"functionType"];
                /* The stitcher reads function.library.bytes to extract the
                 * real MDSZ/OFFT bitcode.  Without this the placeholder has
                 * a hash but no bitcode and libc++abi terminates. */
                [placeholder setValue:library forKey:@"library"];
                if(values)[placeholder setValue:values forKey:@"constantValues"];
            }@catch(NSException *exception){placeholder=nil;}
        }
    }
    static unsigned logs;
    if(__atomic_fetch_add(&logs,1,__ATOMIC_RELAXED)<32){
        char line[224];
        snprintf(line,sizeof(line),"%s %.80s nil ci=%u placeholder=%s",
            tag,name.UTF8String?:"(nil)",ci,placeholder?"ready":"nil");
        pearl_metal_coreimage_log(line);
    }
    if(placeholder)ciInstallBitCodeHash(placeholder,name,tag);
    return placeholder;
}
static IMP ciLibraryNewFunctionOriginal;
static id ciLibraryNewFunctionHook(id self,SEL selector,NSString *name) NS_RETURNS_RETAINED;
static id ciLibraryNewFunctionHook(id self,SEL selector,NSString *name)
{
    id function=((id(*)(id,SEL,NSString *))ciLibraryNewFunctionOriginal)(self,selector,name);
    if(function)return function;
    return ciPlaceholderFunction(self,name,nil,"v11: library newFunction");
}
static IMP ciLibraryConstantsOriginal;
static id ciLibraryConstantsHook(id self,SEL selector,NSString *name,
    MTLFunctionConstantValues *values,NSError **error) NS_RETURNS_RETAINED;
static id ciLibraryConstantsHook(id self,SEL selector,NSString *name,
    MTLFunctionConstantValues *values,NSError **error)
{
    id function=((id(*)(id,SEL,NSString *,MTLFunctionConstantValues *,NSError **))
        ciLibraryConstantsOriginal)(self,selector,name,values,error);
    if(function)return function;
    return ciPlaceholderFunction(self,name,values,"v12: library specialized");
}
static IMP ciNewFunctionOriginal;
static id ciNewFunctionHook(id self,SEL selector,NSString *name) NS_RETURNS_RETAINED;
static id ciNewFunctionHook(id self,SEL selector,NSString *name)
{
    id function=((id(*)(id,SEL,NSString *))ciNewFunctionOriginal)(self,selector,name);
    if(function){
        ciInstallBitCodeHash(function,name,"v10: newFunctionWithName");
        return function;
    }
    id fallback=((id(*)(id,SEL,NSString *))objc_msgSend)(self,
        sel_registerName("functionWithName:"),name);
    static unsigned logs;
    if(__atomic_fetch_add(&logs,1,__ATOMIC_RELAXED)<24){
        char line[224];
        snprintf(line,sizeof(line),"v10: newFunctionWithName %.80s nil fallback=%s class=%s",
            name.UTF8String?:"(nil)",fallback?"ready":"nil",
            fallback?class_getName(object_getClass(fallback)):"(nil)");
        pearl_metal_coreimage_log(line);
    }
    if(fallback&&fallback!=function)ciInstallBitCodeHash(fallback,name,"v10: fallback function");
    return objc_retain(fallback);
}
static void installDiagnostics(void)
{
    Class device=objc_getClass("NBDeviceMethods");
    SEL render=sel_registerName("newRenderPipelineStateWithDescriptor:options:reflection:error:");
    Method method=device?class_getInstanceMethod(device,render):NULL;
    if(!originalRenderPipeline&&method&&!strcmp(method_getTypeEncoding(method),"@48@0:8@16Q24^@32^@40")){
        originalRenderPipeline=method_getImplementation(method);
        method_setImplementation(method,(IMP)diagnosticRenderPipeline);
        pearl_metal_coreimage_log("v5: render refusal diagnostics registered");
    }else pearl_metal_coreimage_log("v5: render diagnostic ABI unavailable or registered");
    SEL tex=sel_registerName("newTextureWithDescriptor:");
    Method tmethod=device?class_getInstanceMethod(device,tex):NULL;
    if(!originalNewTexture&&tmethod&&!strcmp(method_getTypeEncoding(tmethod),"@24@0:8@16")){
        originalNewTexture=method_getImplementation(tmethod);
        method_setImplementation(tmethod,(IMP)remapTexture);
        pearl_metal_coreimage_log("v6: texture remap registered");
    }else pearl_metal_coreimage_log("v6: texture ABI unavailable or registered");
    SEL texs=sel_registerName("newTextureWithDescriptor:iosurface:plane:");
    Method tsmethod=device?class_getInstanceMethod(device,texs):NULL;
    if(!originalNewTextureSurface&&tsmethod&&!strcmp(method_getTypeEncoding(tsmethod),"@40@0:8@16@24Q32")){
        originalNewTextureSurface=method_getImplementation(tsmethod);
        method_setImplementation(tsmethod,(IMP)remapTextureSurface);
        pearl_metal_coreimage_log("v6: surface texture remap registered");
    }else pearl_metal_coreimage_log("v6: surface texture ABI unavailable or registered");
    Class cikernel=objc_getClass("CIKernelLibrary");
    Method cikm=cikernel?class_getInstanceMethod(cikernel,sel_registerName("functionWithName:")):NULL;
    if(cikm&&!ciKernelFunctionOriginal){
        ciKernelFunctionOriginal=method_getImplementation(cikm);
        method_setImplementation(cikm,(IMP)ciKernelFunctionHook);
        pearl_metal_coreimage_log("v9: CIKernelLibrary functionWithName hook registered");
    }else pearl_metal_coreimage_log("v9: CIKernelLibrary functionWithName hook unavailable/present");
    Method cikn=cikernel?class_getInstanceMethod(cikernel,sel_registerName("newFunctionWithName:")):NULL;
    if(cikn&&!ciNewFunctionOriginal&&!strcmp(method_getTypeEncoding(cikn),"@24@0:8@16")){
        ciNewFunctionOriginal=method_getImplementation(cikn);
        method_setImplementation(cikn,(IMP)ciNewFunctionHook);
        pearl_metal_coreimage_log("v10: CIKernelLibrary newFunctionWithName hook registered");
    }else pearl_metal_coreimage_log("v10: CIKernelLibrary newFunctionWithName hook unavailable/present");
    Class nblibrary=objc_getClass("NBLibrary");
    Method nbf=nblibrary?class_getInstanceMethod(nblibrary,sel_registerName("newFunctionWithName:")):NULL;
    if(nbf&&!ciLibraryNewFunctionOriginal&&!strcmp(method_getTypeEncoding(nbf),"@24@0:8@16")){
        ciLibraryNewFunctionOriginal=method_getImplementation(nbf);
        method_setImplementation(nbf,(IMP)ciLibraryNewFunctionHook);
        pearl_metal_coreimage_log("v11: NBLibrary newFunctionWithName hook registered");
    }else pearl_metal_coreimage_log("v11: NBLibrary newFunctionWithName hook unavailable/present");
    Method nbc=nblibrary?class_getInstanceMethod(nblibrary,
        sel_registerName("newFunctionWithName:constantValues:error:")):NULL;
    if(nbc&&!ciLibraryConstantsOriginal&&!strcmp(method_getTypeEncoding(nbc),"@40@0:8@16@24^@32")){
        ciLibraryConstantsOriginal=method_getImplementation(nbc);
        method_setImplementation(nbc,(IMP)ciLibraryConstantsHook);
        pearl_metal_coreimage_log("v12: NBLibrary specialized function hook registered");
    }else pearl_metal_coreimage_log("v12: NBLibrary specialized function hook unavailable/present");
    Class function=objc_getClass("NBFunction");
    Method bit=function?class_getInstanceMethod(function,sel_registerName("bitCodeHash")):NULL;
    if(bit){method_setImplementation(bit,(IMP)ciBitCodeHash);
        pearl_metal_coreimage_log("v8: bitCodeHash fallback registered");
    }else pearl_metal_coreimage_log("v8: bitCodeHash method missing");
    SEL forward=sel_registerName("forwardInvocation:");
    method=function?class_getInstanceMethod(function,forward):NULL;
    if(!originalFunctionForward&&method&&!strcmp(method_getTypeEncoding(method),"v24@0:8@16")){
        originalFunctionForward=method_getImplementation(method);
        if(class_addMethod(function,forward,(IMP)diagnosticFunctionForward,"v24@0:8@16"))
            pearl_metal_coreimage_log("v5: function reflection diagnostics registered");
    }else pearl_metal_coreimage_log("v5: function diagnostic ABI unavailable or registered");
    if(function&&!class_getInstanceMethod(function,sel_registerName("returnType"))){
        if(class_addMethod(function,sel_registerName("returnType"),(IMP)ciReturnType,"@16@0:8"))
            pearl_metal_coreimage_log("v7: function returnType table registered");
        else pearl_metal_coreimage_log("v7: function returnType registration failed");
    }else pearl_metal_coreimage_log("v7: function returnType already present");
    if(function&&!class_getInstanceMethod(function,sel_registerName("arguments"))){
        if(class_addMethod(function,sel_registerName("arguments"),(IMP)ciArguments,"@16@0:8"))
            pearl_metal_coreimage_log("v7: function arguments table registered");
        else pearl_metal_coreimage_log("v7: function arguments registration failed");
    }else pearl_metal_coreimage_log("v7: function arguments already present");
}

static id coreimageFunction(id receiver,SEL selector,NSString *name,
    MTLFunctionConstantValues *values,id pipelineLibrary,NSError **error) NS_RETURNS_RETAINED;
static id coreimageFunction(id receiver,SEL selector,NSString *name,
    MTLFunctionConstantValues *values,id pipelineLibrary,NSError **error)
{
    (void)selector;
    (void)pipelineLibrary;
    id function=[(NBLibrary *)receiver newFunctionWithName:name constantValues:values error:error];
    static unsigned reports;
    if(__atomic_fetch_add(&reports,1,__ATOMIC_RELAXED)<32){
        char line[160];snprintf(line,sizeof(line),"v2: function %.96s result=%s",name.UTF8String?:"(nil)",function?"ready":"nil");
        pearl_metal_coreimage_log(line);
    }
    return function;
}

extern "C" void pearl_metal_install_coreimage_compat(void)
{
    installDiagnostics();
    Class library=objc_getClass("NBLibrary");
    SEL original=sel_registerName("newFunctionWithName:constantValues:error:");
    SEL overload=sel_registerName("newFunctionWithName:constantValues:pipelineLibrary:error:");
    Method method=library?class_getInstanceMethod(library,original):NULL;
    if(!method || strcmp(method_getTypeEncoding(method),"@40@0:8@16@24^@32")){
        pearl_metal_coreimage_log("v2: public function ABI unavailable");return;
    }
    if(class_getInstanceMethod(library,overload)){
        pearl_metal_coreimage_log("v2: pipeline-library overload already present");
    }else{
        bool added=class_addMethod(library,overload,(IMP)coreimageFunction,"@48@0:8@16@24@32^@40");
        pearl_metal_coreimage_log(added?"v2: pipeline-library overload registered":"v2: pipeline-library overload registration failed");
    }
    bool names=class_addMethod(library,sel_registerName("externFunctionNames"),(IMP)externNames,"@16@0:8");
    bool function=class_addMethod(library,sel_registerName("newExternFunctionWithName:"),(IMP)externFunction,"@24@0:8@16");
    pearl_metal_coreimage_log(names&&function?"v4: container extern-name/function interfaces registered":"v4: extern interfaces already present or unavailable");
}
