// SPDX-License-Identifier: MIT
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

enum { PEARL_METAL_LOG_BYTES=200, PEARL_METAL_PHASE_BATCH=5,
       PEARL_METAL_PHASE_READS=2, PEARL_METAL_TIMELINE_BYTES=1024 };

struct pearl_metal_phase {
 uint64_t time;
 uint32_t age,gpu,callback,passes,draws,pixels,replay,submit;
 int32_t start,scheduled,cpu_begin,cpu_end;
};

static inline int pearl_metal_phase_number(const char **at,const char *end,
                                          uint64_t maximum,uint64_t *value){
 const char *p=*at;uint64_t n=0;
 if(p==end || *p<'0' || *p>'9')return 0;
 do{
  unsigned digit=(unsigned)(*p-'0');
  if(n>maximum/10 || (n==maximum/10 && digit>maximum%10))return 0;
  n=n*10+digit;++p;
 }while(p!=end && *p>='0' && *p<='9');
 *at=p;*value=n;return 1;
}

// The frozen frontend emits complete records in this format, in 100-us units:
// t age start gpu ctc passes.draws.Kpixels replay.submit.scheduled.cpu0.cpu1.
// Parse a bounded span: a malformed record must never become a misleading time.
static inline int pearl_metal_phase_parse(const char *text,size_t bytes,
                                          struct pearl_metal_phase *phase){
 static const char delimiters[13]={' ',' ',' ',' ',' ','.','.', ' ','.','.', '.', '.',0};
 static const uint64_t maximum[13]={UINT64_MAX,UINT32_MAX/100,INT32_MAX/100,
  UINT32_MAX/100,UINT32_MAX/100,UINT16_MAX,UINT16_MAX,UINT32_MAX,
  UINT32_MAX/100,UINT32_MAX/100,INT32_MAX/100,INT8_MAX,INT8_MAX};
 if(!text || !phase || !bytes || bytes>=PEARL_METAL_LOG_BYTES)return 0;
 const char *at=text,*end=text+bytes;uint64_t values[13]={0};
 for(unsigned i=0;i<13;++i){
  int signed_field=i==2 || i==10 || i==11 || i==12;
  if(signed_field && at!=end && *at=='-'){
   ++at;
   if(!pearl_metal_phase_number(&at,end,1,&values[i]) || values[i]!=1)return 0;
   values[i]=UINT64_MAX;
  }else if(!pearl_metal_phase_number(&at,end,maximum[i],&values[i]))return 0;
  if(i<12){if(at==end || *at!=delimiters[i])return 0;++at;}
 }
 if(at!=end)return 0;
 phase->time=values[0];phase->age=(uint32_t)values[1];
 phase->start=values[2]==UINT64_MAX?-1:(int32_t)values[2];
 phase->gpu=(uint32_t)values[3];phase->callback=(uint32_t)values[4];
 phase->passes=(uint32_t)values[5];phase->draws=(uint32_t)values[6];
 phase->pixels=(uint32_t)values[7];phase->replay=(uint32_t)values[8];
 phase->submit=(uint32_t)values[9];
 phase->scheduled=values[10]==UINT64_MAX?-1:(int32_t)values[10];
 phase->cpu_begin=values[11]==UINT64_MAX?-1:(int32_t)values[11];
 phase->cpu_end=values[12]==UINT64_MAX?-1:(int32_t)values[12];
 return 1;
}

static inline int pearl_metal_phase_format(char *out,size_t bytes,uint64_t index,
                                           const struct pearl_metal_phase *phase){
 if(!out || !bytes || !phase)return 0;
 char line[256];
 int n=snprintf(line,sizeof line,"Pearl Metal phase: i=%llu t=%llu rep=%u sub=%u sch=%d gpu=%u ctc=%u st=%d rp=%u dr=%u kpx=%u cpu=%d/%d",
  (unsigned long long)index,(unsigned long long)phase->time,phase->replay,
  phase->submit,phase->scheduled,phase->gpu,phase->callback,phase->start,
  phase->passes,phase->draws,phase->pixels,phase->cpu_begin,phase->cpu_end);
 if(n<0 || (size_t)n>=sizeof line || (size_t)n>=bytes || n>=PEARL_METAL_LOG_BYTES)return 0;
 memcpy(out,line,(size_t)n+1);return 1;
}

typedef size_t (*pearl_metal_timeline_read)(uint64_t *,char *,size_t);
typedef void (*pearl_metal_phase_log)(void *,const char *);

// The frontend advances its cursor for every complete record it returns. Split
// all returned records before logging; a single 200-byte log would lose the tail.
// At most ten data/error lines and two overrun notices are emitted per heartbeat.
static inline unsigned pearl_metal_phase_drain(uint64_t *cursor,
 pearl_metal_timeline_read read_timeline,pearl_metal_phase_log log,void *context){
 if(!cursor || !read_timeline || !log)return 0;
 unsigned emitted=0;
 for(unsigned batch=0;batch<PEARL_METAL_PHASE_READS;++batch){
  char timeline[PEARL_METAL_TIMELINE_BYTES]={0},line[PEARL_METAL_LOG_BYTES];
  uint64_t before=*cursor;
  size_t bytes=read_timeline(cursor,timeline,sizeof timeline);
  if(!bytes)break;
  if(bytes>=sizeof timeline || *cursor<before){
   log(context,"Pearl Metal phase-error: invalid timeline length/cursor");break;
  }
  unsigned records=1;
  for(size_t at=0;at<bytes;++at)if(timeline[at]==';')++records;
  if(records>PEARL_METAL_PHASE_BATCH || *cursor<records || *cursor-before<records){
   log(context,"Pearl Metal phase-error: invalid timeline count");break;
  }
  if(*cursor-before>records){
   snprintf(line,sizeof line,"Pearl Metal phase-gap: lost=%llu next=%llu",
    (unsigned long long)(*cursor-before-records),
    (unsigned long long)(*cursor-records+1));log(context,line);
  }
  size_t start=0;
  for(unsigned record=0;record<records;++record){
   size_t end=start;while(end<bytes && timeline[end]!=';')++end;
   struct pearl_metal_phase phase;
   uint64_t index=*cursor-records+record+1;
   if(!pearl_metal_phase_parse(timeline+start,end-start,&phase) ||
      !pearl_metal_phase_format(line,sizeof line,index,&phase))
    snprintf(line,sizeof line,"Pearl Metal phase-error: invalid record i=%llu",
     (unsigned long long)index);
   log(context,line);++emitted;start=end+1;
  }
 }
 return emitted;
}

// A ten-record heartbeat cannot consume every frame from a busy renderer.
// Sample the newest records explicitly so a long session never reports old
// startup timings as the cause of a current slowdown.
static inline unsigned pearl_metal_phase_recent(uint64_t *cursor,uint64_t head,
 pearl_metal_timeline_read read_timeline,pearl_metal_phase_log log,void *context){
 if(!cursor || !read_timeline || !log || head<*cursor)return 0;
 const uint64_t budget=PEARL_METAL_PHASE_BATCH*PEARL_METAL_PHASE_READS;
 if(head-*cursor>budget){
  char line[PEARL_METAL_LOG_BYTES];
  snprintf(line,sizeof line,"Pearl Metal phase-sample: omitted=%llu next=%llu",
   (unsigned long long)(head-*cursor-budget),
   (unsigned long long)(head-budget+1));
  log(context,line);*cursor=head-budget;
 }
 return pearl_metal_phase_drain(cursor,read_timeline,log,context);
}
