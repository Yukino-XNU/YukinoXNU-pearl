#!/usr/bin/env python3
"""Exercise actual scan cache publication with the production channel profile."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
MODEL = r'''
#include <cassert>
#include <cstdio>
#include <cstring>
extern "C" {
#include <lk/wifi_ios.h>
#include <lk/wifi_scan.h>
}
struct IOLock {bool held=false;};
static void IOLockLock(IOLock *l){assert(!l->held);l->held=true;}
static void IOLockUnlock(IOLock *l){assert(l->held);l->held=false;}
#define IOLog std::printf
static unsigned notifications;
static void event(unsigned type){assert(type==10);++notifications;}
static struct {
    IOLock *lock;bool alive,scan_busy,scan_pending;
    unsigned ssid_bytes,scan_count;
    unsigned char ssid[32],bssid[6],channels[32];
    lk_wifi_bss bss[LK_WIFI_SCAN_MAX];
    unsigned known_count;
    lk_wifi_bss known[LK_WIFI_SCAN_MAX];
    struct {unsigned results,scan_done;int scan_error;} status;
} net;
ACTUAL_SOURCE
static unsigned get32(const unsigned char *p){return p[0]|unsigned(p[1])<<8|unsigned(p[2])<<16|unsigned(p[3])<<24;}
int main(){
    IOLock lock;net.lock=&lock;net.alive=net.scan_busy=net.scan_pending=true;
    lk_wifi_ios_state state={};state.country[0]='C';state.country[1]='N';state.scan_dualband=1;
    unsigned char profile[272];unsigned used=0;
    assert(!lk_wifi_ios_get(&state,27,profile,sizeof(profile),&used)&&used==272);
    for(unsigned i=0;i<get32(profile+4);++i){
        unsigned ch=get32(profile+12+12*i);assert(ch<256);net.channels[ch/8]|=1U<<(ch%8);
    }
    lk_wifi_bss ap={};ap.channel=149;ap.bssid[0]=2;ap.bssid[5]=1;
    ap.ssid_bytes=4;memcpy(ap.ssid,"test",4);ap.rssi=-60;
    yukino_wifi_network_scan_bss(&ap);assert(net.scan_count==1&&net.status.results==1);
    ap.rssi=-40;yukino_wifi_network_scan_bss(&ap);
    assert(net.scan_count==1&&net.bss[0].rssi==-40);
    ap.channel=161;ap.bssid[5]=2;yukino_wifi_network_scan_bss(&ap);
    assert(net.scan_count==2&&net.status.results==2);
    unsigned char encoded[LK_WIFI_SCAN_IOS_BYTES];
    for(unsigned i=0;i<net.scan_count;++i){
        assert(!lk_wifi_scan_ios(&net.bss[i],encoded,sizeof(encoded),&used));
        assert(get32(encoded+8)==(i?161U:149U)&&get32(encoded+12)==16);
    }
    /* Honor explicit caller channel/SSID/BSSID filters, even for valid RF. */
    memset(net.channels,0,sizeof(net.channels));net.channels[6/8]|=1U<<(6%8);
    ap.bssid[5]=3;yukino_wifi_network_scan_bss(&ap);assert(net.scan_count==2);
    ap.channel=6;net.ssid_bytes=3;memcpy(net.ssid,"bad",3);
    yukino_wifi_network_scan_bss(&ap);assert(net.scan_count==2);net.ssid_bytes=0;
    net.bssid[0]=2;net.bssid[5]=9;
    yukino_wifi_network_scan_bss(&ap);assert(net.scan_count==2);memset(net.bssid,0,6);
    yukino_wifi_network_scan_bss(&ap);assert(net.scan_count==3);
    yukino_wifi_network_scan_complete(0,22,4);
    assert(!net.scan_busy&&!net.scan_pending&&net.status.scan_done==1&&!net.status.scan_error&&notifications==1);
    ap.bssid[5]=4;yukino_wifi_network_scan_bss(&ap);assert(net.scan_count==3);
    net.alive=false;yukino_wifi_network_scan_complete(-1,0,0);assert(notifications==1&&!lock.held);
    puts("PASS: actual CN channel mask, 149/161 cache/dedup/serialization, caller filters and scan notification");
}
'''


class ScanPublishTests(unittest.TestCase):
    def test_actual_scan_cache_and_5g_results(self):
        source = (ROOT/'application/wifi/kernel_network.cpp').read_text()
        functions = []
        for name in ('bss', 'complete'):
            start = source.index('extern "C" void yukino_wifi_network_scan_'+name+'(')
            end = source.index('\n}', start)+2
            functions.append(source[start:end])
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp)
            (path/'publish.cpp').write_text(MODEL.replace('ACTUAL_SOURCE', '\n'.join(functions)))
            flags = ['-Wall', '-Wextra', '-Werror', '-g', '-fsanitize=address,undefined',
                     '-ffunction-sections', '-fdata-sections', '-I'+str(ROOT/'application/include')]
            for name in ('ios', 'scan'):
                subprocess.run([os.environ.get('HOST_CC', 'cc'), '-std=c11', *flags, '-c',
                                str(ROOT/'application/wifi'/f'{name}.c'), '-o', str(path/f'{name}.o')], check=True)
            subprocess.run([os.environ.get('HOST_CXX', 'c++'), '-std=c++17', *flags, '-Wl,--gc-sections',
                            str(path/'publish.cpp'), str(path/'ios.o'), str(path/'scan.o'),
                            '-o', str(path/'publish')], check=True)
            subprocess.run([str(path/'publish')], check=True, timeout=10,
                           env={**os.environ, 'UBSAN_OPTIONS': 'halt_on_error=1'})

    def test_ios_channel_profile_bounds_and_legacy_fallback(self):
        with tempfile.TemporaryDirectory() as tmp:
            program = Path(tmp)/'ios'
            subprocess.run([os.environ.get('HOST_CC', 'cc'), '-std=c11', '-Wall', '-Wextra', '-Werror',
                            '-g', '-fsanitize=address,undefined', '-I'+str(ROOT/'application/include'),
                            str(ROOT/'build/tests/wifi_ios_test.c'), str(ROOT/'application/wifi/ios.c'),
                            '-o', str(program)], check=True)
            subprocess.run([str(program)], check=True, timeout=10,
                           env={**os.environ, 'UBSAN_OPTIONS': 'halt_on_error=1'})


if __name__ == '__main__':
    unittest.main()
