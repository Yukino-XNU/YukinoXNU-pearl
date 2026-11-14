/* SPDX-License-Identifier: MIT */
/* Finite iOS user-client test: read actual serialized sensor event queues. */
#import <Foundation/Foundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IODataQueueClient.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <stdlib.h>
#include <math.h>
#include <mach/mach_time.h>
#include <sys/sysctl.h>
extern void say(const char *, ...) __attribute__((format(printf,1,2)));
#include <CoreMotion/CoreMotion.h>

struct sensor_check {
 io_connect_t connection;
 mach_vm_address_t mapping;
 mach_vm_size_t bytes;
 unsigned type,event_type,count,errors;
 uint64_t previous;
 uint64_t sender;
};

static double motion_uptime(void){
 mach_timebase_info_data_t scale;
 if(mach_timebase_info(&scale)||!scale.denom)return 0;
 return (double)mach_absolute_time()*scale.numer/scale.denom/1e9;
}

static void motion_run_for(double seconds){
 double deadline=motion_uptime()+seconds;
 for(double remaining=seconds;remaining>0;remaining=deadline-motion_uptime()){
  SInt32 status=CFRunLoopRunInMode(kCFRunLoopDefaultMode,fmin(remaining,0.1),false);
  if(status==kCFRunLoopRunFinished)usleep(10000);
 }
}

static void report_motion_processes(void){
 int mib[]={CTL_KERN,KERN_PROC,KERN_PROC_ALL};size_t bytes=0;
 if(sysctl(mib,3,NULL,&bytes,NULL,0)||bytes>4*1024*1024){say("Pearl CoreMotion: process query unavailable");return;}
 bytes+=32*sizeof(struct kinfo_proc);
 struct kinfo_proc *processes=calloc(1,bytes);
 if(!processes)return;
 int status=sysctl(mib,3,processes,&bytes,NULL,0),location=0,motion=0;
 if(!status)for(size_t i=0;i<bytes/sizeof(*processes);++i){
  if(!strcmp(processes[i].kp_proc.p_comm,"locationd"))location=processes[i].kp_proc.p_pid;
  if(!strcmp(processes[i].kp_proc.p_comm,"motiond"))motion=processes[i].kp_proc.p_pid;
 }
 say("Pearl CoreMotion: process query=%d locationd=%d motiond=%d",status,location,motion);
 free(processes);
}

static int sensor_has_pair(CFDictionaryRef properties,unsigned page,unsigned usage){
 CFTypeRef pairs=CFDictionaryGetValue(properties,CFSTR("DeviceUsagePairs"));
 if(!pairs||CFGetTypeID(pairs)!=CFArrayGetTypeID())return 0;
 for(CFIndex i=0;i<CFArrayGetCount(pairs);++i){
  CFTypeRef pair=CFArrayGetValueAtIndex(pairs,i);
  if(!pair||CFGetTypeID(pair)!=CFDictionaryGetTypeID())continue;
  CFTypeRef p=CFDictionaryGetValue(pair,CFSTR("DeviceUsagePage")),u=CFDictionaryGetValue(pair,CFSTR("DeviceUsage"));
  int64_t pv=0,uv=0;
  if(p&&u&&CFGetTypeID(p)==CFNumberGetTypeID()&&CFGetTypeID(u)==CFNumberGetTypeID()&&
     CFNumberGetValue(p,kCFNumberSInt64Type,&pv)&&CFNumberGetValue(u,kCFNumberSInt64Type,&uv)&&
     pv==page&&uv==usage)return 1;
 }
 return 0;
}

static unsigned sensor_properties(io_service_t service,unsigned primary_page,unsigned primary_usage,unsigned standard_usage){
 CFMutableDictionaryRef properties=NULL;
 if(IORegistryEntryCreateCFProperties(service,&properties,kCFAllocatorDefault,0))return 1;
 const CFStringRef keys[]={CFSTR("PrimaryUsagePage"),CFSTR("PrimaryUsage"),CFSTR("SensorPropertySupported"),CFSTR("SampleInterval"),CFSTR("ReportInterval")};
 int64_t values[5]={0};unsigned errors=0;
 for(unsigned i=0;i<5;++i){
  CFTypeRef value=CFDictionaryGetValue(properties,keys[i]);
  if(!value||CFGetTypeID(value)!=CFNumberGetTypeID()||!CFNumberGetValue(value,kCFNumberSInt64Type,&values[i]))errors++;
 }
 if(values[0]!=primary_page||values[1]!=primary_usage||values[2]!=9||values[3]<=0||values[4]!=values[3])errors++;
 int standard=sensor_has_pair(properties,0x20,standard_usage),primary=sensor_has_pair(properties,primary_page,primary_usage);
 if(!standard||!primary)errors++;
 say("Pearl sensor check: usage=%llx/%llx capabilities=%llx sample=%lld report=%lld aliases=%d/%d property_errors=%u",
     (unsigned long long)values[0],(unsigned long long)values[1],(unsigned long long)values[2],(long long)values[3],(long long)values[4],standard,primary,errors);
 CFRelease(properties);return errors;
}

struct motion_report {
 unsigned count,errors,phase_count[3];
 double previous,first[3],last[3],minimum_norm,maximum_norm;
};
static const char *motion_names[]={"accelerometer","gyro","magnetometer"};

@interface PearlMotionProbe : NSObject {
@public
 struct motion_report reports[3];
 unsigned phase;
 BOOL accepting;
}
- (void)record:(unsigned)type timestamp:(double)time x:(double)x y:(double)y z:(double)z error:(NSError *)error;
@end
@implementation PearlMotionProbe
- (void)record:(unsigned)type timestamp:(double)time x:(double)x y:(double)y z:(double)z error:(NSError *)error {
 @synchronized(self){
  if(!accepting||type>=3)return;
  struct motion_report *r=&reports[type];double age=motion_uptime()-time;
  if(error||!isfinite(time)||time<=0||time<=r->previous||age < -0.5||age>5||!isfinite(x)||!isfinite(y)||!isfinite(z)){
   if(++r->errors<=3)say("Pearl CoreMotion: %s callback invalid error=%s/%ld time=%.6f previous=%.6f age=%.6f",motion_names[type],error?error.domain.UTF8String:"none",(long)error.code,time,r->previous,age);
   return;
  }
  double norm=sqrt(x*x+y*y+z*z);
  if(!isfinite(norm)){r->errors++;return;}
  if(!r->count||norm<r->minimum_norm)r->minimum_norm=norm;
  if(norm>r->maximum_norm)r->maximum_norm=norm;
  r->previous=time;r->count++;
  if(!r->phase_count[phase]++)r->first[phase]=time;
  r->last[phase]=time;
  if(r->count<=3||r->phase_count[phase]==1)say("Pearl CoreMotion: %s callback phase=%u time=%.6f age=%.6f xyz=%.6f/%.6f/%.6f",motion_names[type],phase,time,age,x,y,z);
 }
}
@end

static void start_motion_callbacks(CMMotionManager *manager,NSOperationQueue *queue,PearlMotionProbe *probe){
 [manager startAccelerometerUpdatesToQueue:queue withHandler:^(CMAccelerometerData *data,NSError *error){
  CMAcceleration v={0,0,0};if(data)v=data.acceleration;[probe record:0 timestamp:data.timestamp x:v.x y:v.y z:v.z error:error];
 }];
 [manager startGyroUpdatesToQueue:queue withHandler:^(CMGyroData *data,NSError *error){
  CMRotationRate v={0,0,0};if(data)v=data.rotationRate;[probe record:1 timestamp:data.timestamp x:v.x y:v.y z:v.z error:error];
 }];
 [manager startMagnetometerUpdatesToQueue:queue withHandler:^(CMMagnetometerData *data,NSError *error){
  CMMagneticField v={0,0,0};if(data)v=data.magneticField;[probe record:2 timestamp:data.timestamp x:v.x y:v.y z:v.z error:error];
 }];
}

static void stop_motion_callbacks(CMMotionManager *manager){
 [manager stopAccelerometerUpdates];[manager stopGyroUpdates];[manager stopMagnetometerUpdates];
}

static unsigned check_coremotion(void){
 unsigned failed=0;
 CMMotionManager *manager=nil;NSOperationQueue *queue=nil;PearlMotionProbe *probe=nil;
 @try {
  report_motion_processes();
  manager=[[CMMotionManager alloc]init];
  BOOL available[3]={NO,NO,NO};
  for(unsigned tick=0;tick<=100;++tick){
   available[0]=manager.accelerometerAvailable;available[1]=manager.gyroAvailable;available[2]=manager.magnetometerAvailable;
   if(tick==0||tick==10||tick==30||tick==50||tick==100)
    say("Pearl CoreMotion: availability delay_ms=%u accel=%d gyro=%d magnet=%d device_motion=%d",tick*100,available[0],available[1],available[2],manager.deviceMotionAvailable);
   if(tick>=10&&available[0]&&available[1]&&available[2])break;
   if(tick<100)motion_run_for(0.1);
  }
  report_motion_processes();
  queue=[[NSOperationQueue alloc]init];queue.maxConcurrentOperationCount=1;queue.name=@"org.pearl.sensor-check";
  probe=[[PearlMotionProbe alloc]init];probe->accepting=YES;
  manager.accelerometerUpdateInterval=0.02;manager.gyroUpdateInterval=0.02;manager.magnetometerUpdateInterval=0.1;
  start_motion_callbacks(manager,queue,probe);motion_run_for(3);
  manager.accelerometerUpdateInterval=0.04;manager.gyroUpdateInterval=0.04;manager.magnetometerUpdateInterval=0.2;
  @synchronized(probe){probe->phase=1;}
  motion_run_for(3);stop_motion_callbacks(manager);motion_run_for(0.3);
  @synchronized(probe){probe->phase=2;}
  start_motion_callbacks(manager,queue,probe);motion_run_for(3);stop_motion_callbacks(manager);motion_run_for(0.3);
  @synchronized(probe){
   probe->accepting=NO;
   for(unsigned i=0;i<3;++i){
    struct motion_report *r=&probe->reports[i];
    if(!available[i]||r->errors||r->phase_count[0]<2||r->phase_count[1]<2||r->phase_count[2]<2)failed++;
    say("Pearl CoreMotion: result %s available=%d callbacks=%u errors=%u phases=%u/%u/%u norm=%.6f..%.6f",
        motion_names[i],available[i],r->count,r->errors,r->phase_count[0],r->phase_count[1],r->phase_count[2],r->minimum_norm,r->maximum_norm);
    for(unsigned p=0;p<3;++p){
     double mean=r->phase_count[p]>1?(r->last[p]-r->first[p])/(r->phase_count[p]-1):0;
     say("Pearl CoreMotion: interval %s phase=%u requested=%.3f observed_mean=%.6f",motion_names[i],p,i==2?(p?0.2:0.1):(p?0.04:0.02),mean);
    }
   }
  }
 } @catch(NSException *error){say("Pearl CoreMotion: exception %s",error.name.UTF8String);failed++;}
 @finally {
  stop_motion_callbacks(manager);
  if(probe)@synchronized(probe){probe->accepting=NO;}
  [queue cancelAllOperations];
 }
 say("Pearl CoreMotion: finite callbacks result=%u",failed);
 return failed;
}

int pearl_check_sensors(void){
 struct sensor_check states[5]={{0}};
 const unsigned types[5]={1,4,2,5,71},events[5]={13,20,21,12,15},usages[5]={0x73,0x76,0x83,0x41,0x33};
 const unsigned primary_pages[5]={0xff00,0xff00,0xff00,0x20,0x20},primary_usages[5]={3,9,10,0x41,0x33};
 for(unsigned i=0;i<5;++i){
  states[i].type=types[i];states[i].event_type=events[i];
  CFMutableDictionaryRef match=IOServiceMatching("IOHIDEventService");
  unsigned sensorPage=primary_pages[i];
  CFNumberRef page=CFNumberCreate(kCFAllocatorDefault,kCFNumberIntType,&sensorPage);
  CFNumberRef usage=CFNumberCreate(kCFAllocatorDefault,kCFNumberIntType,&primary_usages[i]);
  CFMutableDictionaryRef properties=CFDictionaryCreateMutable(kCFAllocatorDefault,0,&kCFTypeDictionaryKeyCallBacks,&kCFTypeDictionaryValueCallBacks);
  CFDictionarySetValue(properties,CFSTR("PrimaryUsagePage"),page);
  CFDictionarySetValue(properties,CFSTR("PrimaryUsage"),usage);
  CFDictionarySetValue(match,CFSTR("IOPropertyMatch"),properties);
  CFRelease(properties);CFRelease(page);CFRelease(usage);
  io_service_t service=IOServiceGetMatchingService(MACH_PORT_NULL,match);
  if(!service){say("Pearl sensor check: type=%u service absent",types[i]);continue;}
  states[i].errors+=sensor_properties(service,primary_pages[i],primary_usages[i],usages[i]);
  if(IORegistryEntryGetRegistryEntryID(service,&states[i].sender))states[i].errors++;
  kern_return_t status=IOServiceOpen(service,mach_task_self(),0x65737563,&states[i].connection);
  IOObjectRelease(service);
  uint64_t option=0;
  if(!status)status=IOConnectCallScalarMethod(states[i].connection,0,&option,1,NULL,NULL);
  if(!status)status=IOConnectMapMemory64(states[i].connection,0,mach_task_self(),&states[i].mapping,&states[i].bytes,kIOMapAnywhere);
  say("Pearl sensor check: type=%u userclient=%x queue=%llu",types[i],status,states[i].bytes);
  if(status)states[i].errors++;
 }
 for(unsigned tick=0;tick<100;++tick){
  for(unsigned i=0;i<5;++i){
   struct sensor_check *s=&states[i];
   if(!s->mapping||s->bytes<12)continue;
   IODataQueueMemory *queue=(IODataQueueMemory *)(uintptr_t)s->mapping;
   if(queue->queueSize>s->bytes-12){s->errors++;continue;}
   for(unsigned n=0;n<128&&IODataQueueDataAvailable(queue);++n){
    unsigned char raw[512];uint32_t size=sizeof raw;
    if(IODataQueueDequeue(queue,raw,&size)){s->errors++;break;}
    /* IOHIDSystemQueueElement is 28 bytes; the first event's base data is
     * size/type/options/depth, followed by the 16.16 x/y/z payload. */
    uint64_t time=0,sender=0;uint32_t count=0,type=0,event_bytes=0;
    if(size<44){s->errors++;continue;}
    memcpy(&time,raw,8);memcpy(&sender,raw+8,8);memcpy(&count,raw+24,4);memcpy(&event_bytes,raw+28,4);memcpy(&type,raw+32,4);
    if(s->type==71){
     if(!time||time<=s->previous||sender!=s->sender||count!=1||type!=s->event_type||event_bytes<16||event_bytes>size-28){s->errors++;continue;}
     s->previous=time;s->count++;
     if(s->count<=3){int32_t raw0=0,raw1=0;memcpy(&raw0,raw+36,4);memcpy(&raw1,raw+40,4);say("Pearl sensor check: type=71 event=15 time=%llu words=%d/%d",time,raw0,raw1);}
     continue;
    }
    if(size<56){s->errors++;continue;}
    if(!time||time<=s->previous||sender!=s->sender||count!=1||type!=s->event_type||event_bytes<28||event_bytes>size-28){s->errors++;continue;}
    s->previous=time;s->count++;
    if(s->count<=3){int32_t values[3];memcpy(values,raw+44,12);say("Pearl sensor check: type=%u event=%u time=%llu values=%d/%d/%d",s->type,type,time,values[0],values[1],values[2]);}
   }
  }
  usleep(100000);
 }
 unsigned failed=0;
 for(unsigned i=0;i<5;++i){
  struct sensor_check *s=&states[i];
  if(!s->count||s->errors)failed++;
  say("Pearl sensor check: result type=%u events=%u errors=%u",s->type,s->count,s->errors);
  if(s->mapping)IOConnectUnmapMemory64(s->connection,0,mach_task_self(),s->mapping);
  if(s->connection){uint64_t option=0;IOConnectCallScalarMethod(s->connection,1,&option,1,NULL,NULL);IOServiceClose(s->connection);}
 }
 say("Pearl sensor check: finite iOS queues result=%u",failed);
 extern int pearl_audit_eventsystem(void);
 failed+=pearl_audit_eventsystem();
 failed+=check_coremotion();
 return failed?-1:0;
}
