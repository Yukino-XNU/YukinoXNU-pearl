// SPDX-License-Identifier: MIT
// Bounded MTLB function-list reader. Names/types are taken from the container,
// never inferred from shader labels or fabricated for an unsupported library.
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>
typedef int (*pearl_function_visitor)(void *,const unsigned char *,size_t,unsigned);
static inline uint64_t pearl_metal_u64(const unsigned char *p){
    uint64_t v=0;for(unsigned i=0;i<8;++i)v|=(uint64_t)p[i]<<(8*i);return v;
}
static inline uint32_t pearl_metal_u32(const unsigned char *p){
    return (uint32_t)p[0]|((uint32_t)p[1]<<8)|((uint32_t)p[2]<<16)|((uint32_t)p[3]<<24);
}
static inline int pearl_metal_functions(const unsigned char *bytes,size_t length,
    pearl_function_visitor visit,void *context)
{
    if(!bytes||length<88||length>64U*1024U*1024U||memcmp(bytes,"MTLB",4))return -1;
    uint64_t at64=pearl_metal_u64(bytes+24);
    if(at64>length-4)return -1;
    size_t at=(size_t)at64;unsigned count=pearl_metal_u32(bytes+at);at+=4;
    if(count>4096)return -1;
    for(unsigned i=0;i<count;++i){
        if(at>length-4)return -1;
        unsigned size=pearl_metal_u32(bytes+at);
        if(size<8||size>length-at)return -1;
        size_t end=at+size,t=at+4,name_bytes=0;
        const unsigned char *name=NULL;unsigned type=0;int have_type=0,ended=0;
        while(t+4<=end){
            if(!memcmp(bytes+t,"ENDT",4)){ended=1;break;}
            if(t+6>end)return -1;
            unsigned n=bytes[t+4]|((unsigned)bytes[t+5]<<8);
            if(n>end-t-6)return -1;
            const unsigned char *value=bytes+t+6;
            if(!memcmp(bytes+t,"NAME",4)){
                if(name||!n||n>256)return -1;
                name=value;name_bytes=strnlen((const char *)value,n);
                if(!name_bytes||name_bytes==n)return -1;
            }else if(!memcmp(bytes+t,"TYPE",4)){
                if(have_type||n!=1)return -1;
                have_type=1;type=value[0];
            }
            t+=6+n;
        }
        if(!ended||!name||!have_type)return -1;
        if(visit&&visit(context,name,name_bytes,type))return -1;
        at=end;
    }
    return 0;
}
