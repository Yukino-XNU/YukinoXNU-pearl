// SPDX-License-Identifier: MIT
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

struct PearlMetalProbeCheck {
 size_t wrong, poison, zero;
 uint32_t first, middle;
 int valid;
};

// Check only active pixels; padding and unaligned CPU mappings are permitted.
static inline struct PearlMetalProbeCheck pearl_metal_probe_check(
 const void *memory,size_t bytes,size_t row,size_t width,size_t height,uint32_t expected){
 struct PearlMetalProbeCheck result={0,0,0,0,0,0};
 if(!memory||!width||!height||width>SIZE_MAX/4||width>SIZE_MAX/height)return result;
 size_t active=width*4;
 if(row<active||bytes<active||(height-1)>(bytes-active)/row)return result;
 const unsigned char *base=(const unsigned char *)memory;
 result.valid=1;
 memcpy(&result.first,base,4);
 memcpy(&result.middle,base+(height/2)*row+(width/2)*4,4);
 for(size_t y=0;y<height;++y)for(size_t x=0;x<width;++x){
  uint32_t pixel;memcpy(&pixel,base+y*row+x*4,4);
  result.wrong+=pixel!=expected;
  result.poison+=pixel==0xaaaaaaaaU;
  result.zero+=pixel==0;
 }
 return result;
}

static inline size_t pearl_metal_probe_guard(const void *memory,size_t bytes,
 size_t offset,size_t count){
 if(!memory||offset>bytes||count>bytes-offset)return SIZE_MAX;
 const unsigned char *p=(const unsigned char *)memory;size_t wrong=0;
 for(size_t i=0;i<bytes;++i)if((i<offset||i-offset>=count)&&p[i]!=0xaa)++wrong;
 return wrong;
}
