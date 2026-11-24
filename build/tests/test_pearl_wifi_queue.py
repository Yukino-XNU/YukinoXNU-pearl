#!/usr/bin/env python3
"""The MCU queue getters retain requests while a user ioctl holds their lock."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT=Path(__file__).resolve().parents[2]
HARNESS=r'''
#include <cassert>
#include <cstring>
extern "C" {
#include <lk/wifi_station.h>
#include <lk/wifi_scan.h>
}
struct IOLock {bool held=false;};
static bool IOLockTryLock(IOLock *l){if(l->held)return false;l->held=true;return true;}
static void IOLockUnlock(IOLock *l){assert(l->held);l->held=false;}
static struct {
 IOLock *lock;bool alive,pending,inflight,scan_pending,join_pending,disconnect_pending;
 unsigned requested,tx_head,tx_count;
 lk_wifi_join join;lk_wifi_bss join_ap;
 struct {unsigned size;unsigned char data[LK_WIFI_STATION_FRAME];} tx[64];
} net;
ACTUAL_SOURCE
int main(){
 IOLock lock;net.lock=&lock;net.alive=true;
 net.pending=net.scan_pending=net.join_pending=net.disconnect_pending=true;
 net.requested=1;net.join.ssid_bytes=3;std::memcpy(net.join.ssid,"abc",3);
 net.join_ap.channel=6;net.tx_count=1;net.tx[0].size=2;net.tx[0].data[0]=1;net.tx[0].data[1]=2;
 unsigned enabled=99,bytes=99;unsigned char data[8]={0};lk_wifi_join join={};lk_wifi_bss ap={};
 lock.held=true;
 assert(!yukino_wifi_network_request(&enabled)&&enabled==99&&net.pending);
 assert(!yukino_wifi_network_scan_request()&&net.scan_pending);
 assert(!yukino_wifi_network_join_request(&join,&ap)&&net.join_pending&&net.join.ssid_bytes==3);
 assert(!yukino_wifi_network_disconnect_request()&&net.disconnect_pending);
 assert(!yukino_wifi_network_transmit(data,sizeof(data),&bytes)&&bytes==99&&net.tx_count==1);
 lock.held=false;
 assert(yukino_wifi_network_request(&enabled)&&enabled==1&&!net.pending&&net.inflight);
 assert(yukino_wifi_network_scan_request()&&!net.scan_pending);
 assert(yukino_wifi_network_join_request(&join,&ap)&&join.ssid_bytes==3&&ap.channel==6&&!net.join_pending);
 assert(!net.join.ssid_bytes); /* secret storage cleared only after taking request */
 assert(yukino_wifi_network_disconnect_request()&&!net.disconnect_pending);
 assert(!yukino_wifi_network_transmit(data,1,&bytes)&&net.tx_count==1);
 assert(yukino_wifi_network_transmit(data,sizeof(data),&bytes)&&bytes==2&&!net.tx_count&&data[0]==1&&data[1]==2);
 assert(!lock.held&&!yukino_wifi_network_request(&enabled)&&!yukino_wifi_network_scan_request());
 return 0;
}
'''

class QueueTests(unittest.TestCase):
    def test_contended_queues_do_not_block_or_consume(self):
        source=(ROOT/'application/wifi/kernel_network.cpp').read_text();functions=[]
        for name in ('request','scan_request','join_request','disconnect_request','transmit'):
            a=source.index('extern "C" int yukino_wifi_network_'+name+'(')
            b=source.index('\n}',a)+2;functions.append(source[a:b])
        with tempfile.TemporaryDirectory() as tmp:
            p=Path(tmp);(p/'queue.cpp').write_text(HARNESS.replace('ACTUAL_SOURCE','\n'.join(functions)))
            flags=['-Wall','-Wextra','-Werror','-Wno-misleading-indentation','-g',
                   '-fsanitize=address,undefined','-I'+str(ROOT/'application/include')]
            subprocess.run([os.environ.get('HOST_CC','cc'),'-std=c11',*flags,'-c',
                str(ROOT/'application/wifi/station_wire.c'),'-o',str(p/'wire.o')],check=True)
            subprocess.run([os.environ.get('HOST_CC','cc'),'-std=c11',*flags,'-c',
                str(ROOT/'application/wifi/ios.c'),'-o',str(p/'ios.o')],check=True)
            subprocess.run([os.environ.get('HOST_CXX','c++'),'-std=c++17',*flags,
                str(p/'queue.cpp'),str(p/'wire.o'),str(p/'ios.o'),'-o',str(p/'queue')],check=True)
            subprocess.run([str(p/'queue')],check=True,timeout=10,
                env={**os.environ,'UBSAN_OPTIONS':'halt_on_error=1'})

if __name__=='__main__':unittest.main()
