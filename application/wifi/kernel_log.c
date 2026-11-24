/* SPDX-License-Identifier: MIT */
#include <lk/pearl_wifi_checkpoint.h>
#include <libkern/libkern.h>
#include <stdarg.h>
#include <mach/mach_time.h>
#include <kern/clock.h>
extern void pearl_usb_console_write(const char *,int);
extern void yukino_pstore_append(const char *,unsigned);
static unsigned long long progress;
static unsigned pstore_bytes;

void pearl_wifi_progress_mark(unsigned operation,unsigned address)
{
    __atomic_store_n(&progress,((unsigned long long)operation<<32)|address,__ATOMIC_RELEASE);
}
unsigned long long pearl_wifi_progress_get(void)
{ return __atomic_load_n(&progress,__ATOMIC_ACQUIRE); }

int pearl_wifi_log(const char *format,...)
{
    if(!format)return 0;
    char line[512];va_list args;
    va_start(args,format);
    int n=vsnprintf(line,sizeof(line),format,args);
    va_end(args);
    if(n<=0)return 0;
    if((unsigned)n>=sizeof(line)){n=sizeof(line)-1;line[n-1]='\n';}
    /* Independent of USB, VFS and raw-log storage. Cap this boot's Wi-Fi
     * contribution so it cannot consume the entire shared ramoops zone. */
    unsigned used=__atomic_load_n(&pstore_bytes,__ATOMIC_RELAXED);
    unsigned reserved=(unsigned)n+64U;
    if(used<=32768U-reserved && __atomic_compare_exchange_n(&pstore_bytes,&used,
       used+reserved,0,__ATOMIC_RELAXED,__ATOMIC_RELAXED)){
        uint64_t ns=0;absolutetime_to_nanoseconds(mach_absolute_time(),&ns);
        char record[576];int bytes=snprintf(record,64,"WIFI t=%llu us ",(unsigned long long)(ns/1000));
        if(bytes>0 && bytes<64){
            memcpy(record+bytes,line,(unsigned)n);
            yukino_pstore_append(record,(unsigned)bytes+(unsigned)n);
        }
    }
    pearl_usb_console_write(line,n);
    return n;
}
