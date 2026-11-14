#!/usr/bin/env python3
"""Validate sensor units, signed extremes and stable HID service selection."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

ROOT=Path(__file__).resolve().parents[2]
HARNESS=r'''
#include <lk/pearl_sensors.h>
#include <assert.h>
#include <limits.h>
#include <stdlib.h>
#include <stdio.h>
int main(void){
 struct pearl_sensor_metadata m={.type=1,.gain=1000};int raw[3]={0,0,9807},fixed[3];
 assert(!pearl_sensor_fixed(&m,raw,fixed)&&!fixed[0]&&!fixed[1]);
 assert(abs(fixed[2]+65536)<4); /* face-up gravity approximately -1 g */
 raw[0]=-9807;assert(!pearl_sensor_fixed(&m,raw,fixed)&&abs(fixed[0]-65536)<4);
 m.type=4;m.gain=1000000;raw[0]=1000000;raw[1]=-2000000;raw[2]=500000;
 assert(!pearl_sensor_fixed(&m,raw,fixed)&&fixed[0]==65536&&fixed[1]==-131072&&fixed[2]==32768);
 m.type=2;m.gain=1000;raw[0]=25000;raw[1]=-15000;raw[2]=0;
 assert(!pearl_sensor_fixed(&m,raw,fixed)&&fixed[0]==25*65536&&fixed[1]==-15*65536);
 for(unsigned type=1;type<=5;++type){
  if(pearl_sensor_slot(type)<0)continue;
  m.type=type;
  for(unsigned gain=1;gain<=1000000;gain*=10){
   m.gain=gain;raw[0]=INT_MIN;raw[1]=INT_MAX;raw[2]=0;
   assert(!pearl_sensor_fixed(&m,raw,fixed));
   assert(fixed[0]!=INT_MIN&&fixed[1]!=INT_MIN&&fixed[2]==0);
  }
 }
 m.gain=0;assert(pearl_sensor_fixed(&m,raw,fixed));
 m.gain=1000001;assert(pearl_sensor_fixed(&m,raw,fixed));
 assert(pearl_sensor_slot(1)==0&&pearl_sensor_slot(4)==1&&pearl_sensor_slot(2)==2&&pearl_sensor_slot(5)==3&&pearl_sensor_slot(3)<0);
 struct pearl_sensor_clock clock={0};lk_u64 host=0;
 assert(!pearl_sensor_time_ns(&clock,9000000000ULL,100000000000ULL,&host)&&host==100000000000ULL);
 assert(!pearl_sensor_time_ns(&clock,8980000000ULL,120000000000ULL,&host)&&host==99980000000ULL);
 assert(!pearl_sensor_time_ns(&clock,9100000000ULL,130000000000ULL,&host)&&host==100100000000ULL);
 assert(!pearl_sensor_time_ns(&clock,10000000000ULL,200000000000ULL,&host)&&host==101000000000ULL);
 assert(pearl_sensor_time_ns(&clock,~(lk_u64)0,200000000000ULL,&host));
 struct pearl_sensor_clock underflow={1000,100,1};
 assert(pearl_sensor_time_ns(&underflow,900,100,&host));
 assert(!pearl_sensor_time_ns(&underflow,901,100,&host)&&host==1);
 assert(pearl_sensor_time_ns(NULL,1,1,&host)&&pearl_sensor_time_ns(&clock,0,1,&host)&&pearl_sensor_time_ns(&clock,1,0,&host)&&pearl_sensor_time_ns(&clock,1,1,NULL));
 puts("SCP -> HID: physical units, signed bounds, NaN exclusion and shared clock overflow/underflow PASS");
}
'''

class SensorTests(unittest.TestCase):
    def test_actual_sensor_service(self):
        with tempfile.TemporaryDirectory() as directory:
            p=Path(directory)
            for header in ('IOKit/IOService.h','IOKit/IOLib.h','libkern/c++/OSNumber.h',
                           'libkern/c++/OSDictionary.h','libkern/c++/OSArray.h','kern/clock.h','IOHIDEventService.h','IOHIDEvent.h'):
                target=p/header;target.parent.mkdir(parents=True,exist_ok=True)
                target.write_text('#include "sensor_iokit_stubs.h"\n')
            # Read the dependency's real key/capability/usage declarations.
            provider=ROOT/'build/tools/iohid-1915-source/IOHIDFamily'
            (p/'IOHIDKeys.h').write_text('#include "IOHIDDeviceKeys.h"\n#define kIOHIDSampleIntervalKey "SampleInterval"\n')
            flags=['-g','-Wall','-Wextra','-Werror','-fsanitize=address,undefined',
                   '-I'+str(p),'-I'+str(ROOT/'build/tests'),'-I'+str(ROOT/'application/include'),'-I'+str(provider)]
            subprocess.run([os.environ.get('HOST_CC','cc'),'-std=c11',*flags,'-c',
                            str(ROOT/'devices/mediatek/xiaomi-pearl/sensor_values.c'),'-o',str(p/'values.o')],check=True)
            subprocess.run([os.environ.get('HOST_CXX','c++'),'-std=c++17',*flags,
                            str(ROOT/'build/tests/pearl_sensor_service_test.cpp'),str(p/'values.o'),'-o',str(p/'service')],check=True)
            subprocess.run([str(p/'service')],check=True,timeout=20)

    def test_physical_values_and_extreme_bounds(self):
        with tempfile.TemporaryDirectory() as directory:
            p=Path(directory);source=p/'values.c';source.write_text(HARNESS)
            binary=p/'values'
            subprocess.run([os.environ.get('HOST_CC','cc'),'-std=c11','-O2','-g','-Wall','-Wextra','-Werror',
                '-fsanitize=address,undefined','-I'+str(ROOT/'application/include'),str(source),
                str(ROOT/'devices/mediatek/xiaomi-pearl/sensor_values.c'),'-o',str(binary)],check=True)
            subprocess.run([str(binary)],check=True,timeout=20)

if __name__=='__main__':unittest.main()
