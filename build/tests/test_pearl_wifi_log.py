#!/usr/bin/env python3
"""CDC diagnostic formatting stays bounded and avoids ordinary console I/O."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT=Path(__file__).resolve().parents[2]
HARNESS=r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <lk/pearl_wifi_checkpoint.h>
static unsigned writes,bytes;
static unsigned persistent_writes,persistent_bytes;
static char captured[512];
static char record[576];
uint64_t mach_absolute_time(void){return 123456000;}
void absolutetime_to_nanoseconds(uint64_t ticks,uint64_t *out){*out=ticks;}
void yukino_pstore_append(const char *p,unsigned n){
    assert(n<sizeof(record));memcpy(record,p,n);record[n]=0;
    ++persistent_writes;persistent_bytes+=n;
}
void pearl_usb_console_write(const char *p,int n){
    assert(n>0&&n<512);++writes;bytes=(unsigned)n;memcpy(captured,p,n);
}
int main(void){
    assert(pearl_wifi_log(NULL)==0&&!writes);
    assert(pearl_wifi_log("%s","")==0&&!writes);
    assert(pearl_wifi_log("RX=%08x rc=%d\n",7,-1)==18&&writes==1&&bytes==18);
    assert(!memcmp(captured,"RX=00000007 rc=-1\n",18));
    assert(persistent_writes==1&&!strcmp(record,"WIFI t=123456 us RX=00000007 rc=-1\n"));
    pearl_wifi_progress_mark(PEARL_WIFI_READ_BEGIN,0x18000120);
    assert(pearl_wifi_progress_get()==0x0000000718000120ULL);
    char long_message[1024];memset(long_message,'x',sizeof(long_message)-1);long_message[1023]=0;
    assert(pearl_wifi_log("%s",long_message)==511&&writes==2&&bytes==511&&captured[510]=='\n');
    for(unsigned i=0;i<1000;++i)pearl_wifi_log("%s",long_message);
    assert(persistent_bytes<=32768&&persistent_writes<1000&&writes==1002);
    return 0;
}
'''

class LogTests(unittest.TestCase):
    def test_direct_cdc_formatting(self):
        with tempfile.TemporaryDirectory() as tmp:
            p=Path(tmp);h=p/'libkern/libkern.h';h.parent.mkdir(parents=True)
            h.write_text('#include <stdio.h>\n#include <string.h>\n')
            clock=p/'mach/mach_time.h';clock.parent.mkdir(parents=True)
            clock.write_text('#include <stdint.h>\nuint64_t mach_absolute_time(void);\nvoid absolutetime_to_nanoseconds(uint64_t,uint64_t *);\n')
            kernel_clock=p/'kern/clock.h';kernel_clock.parent.mkdir(parents=True)
            kernel_clock.write_text('')
            (p/'log.c').write_text(HARNESS)
            subprocess.run([os.environ.get('HOST_CC','cc'),'-std=c11','-Wall','-Wextra','-Werror',
                '-fsanitize=address,undefined','-g','-I'+str(p),'-I'+str(ROOT/'application/include'),
                str(p/'log.c'),str(ROOT/'application/wifi/kernel_log.c'),'-o',str(p/'log')],check=True)
            subprocess.run([str(p/'log')],check=True,timeout=10,
                env={**os.environ,'UBSAN_OPTIONS':'halt_on_error=1'})

if __name__=='__main__':unittest.main()
