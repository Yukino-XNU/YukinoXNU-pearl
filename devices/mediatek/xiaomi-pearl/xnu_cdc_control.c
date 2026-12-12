/* SPDX-License-Identifier: MIT */
struct nameidata;
#include <lk/pearl_cdc_control.h>
#include <lk/pearl_control_codec.h>
#include <lk/pearl_wifi_checkpoint.h>
#include <lk/pearl_screen.h>
#include <libkern/libkern.h>
#include <libkern/zlib.h>
#include <kern/kalloc.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>
#include <lk/pearl_display_stats.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <IOKit/IOLib.h>
#include <sys/reboot.h>
#include <sys/proc.h>
#include <sys/mount.h>
#include <sys/vnode.h>
#include <sys/vnode_if.h>
#include <sys/namei.h>
#include <sys/uio.h>
#include <sys/fcntl.h>

extern vm_offset_t ml_io_map(vm_offset_t,vm_size_t);
extern void pearl_ui_inventory_start(void);
extern void pearl_usb_console_write(const char *,int);
extern const char version[];
extern uint64_t max_mem_actual;
extern unsigned int debug_boot_arg;
static struct sxnu_control_state control;
static unsigned char reply[SXNU_CONTROL_REPLY_BYTES];
static unsigned reply_bytes,reply_reboot,reboot_queued,reboot_seq,worker_ready;
static unsigned reply_debugger,debugger_pending,debugger_seq,debugger_armed;
static unsigned debugger_reserved;
static volatile unsigned reboot_armed;
static volatile uint32_t *watchdog;
static volatile unsigned watchdog_gate;
static unsigned guard_owned;
static uint32_t guard_mode;
static unsigned char *shot_pixels,*shot_raw;
static unsigned shot_ready;
static volatile unsigned shot_state,shot_worker,shot_generation;
static unsigned shot_width,shot_height,shot_off,shot_bytes,shot_crc,shot_raw_bytes,shot_raw_crc,shot_tries;
static unsigned shot_input_layer;

static int watchdog_take(void)
{
    unsigned empty=0;
    return __atomic_compare_exchange_n(&watchdog_gate,&empty,1,0,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED);
}
static void watchdog_release(void)
{ __atomic_store_n(&watchdog_gate,0,__ATOMIC_RELEASE); }

int pearl_cdc_debugger_begin(void)
{
    if(!worker_ready||!watchdog||reboot_queued||!watchdog_take())return 0;
    /* Parked CPUs cannot pet the Wi-Fi watchdog. Keep its owner and any
     * pending restart intact, and exclude new watchdog arms until resume. */
    int idle=!__atomic_load_n(&debugger_reserved,__ATOMIC_ACQUIRE)&&
        !__atomic_load_n(&reboot_armed,__ATOMIC_ACQUIRE)&&
        !guard_owned&&!(watchdog[0]&1U);
    if(idle)__atomic_store_n(&debugger_reserved,1,__ATOMIC_RELEASE);
    watchdog_release();
    return idle;
}

void pearl_cdc_debugger_end(void)
{ __atomic_store_n(&debugger_reserved,0,__ATOMIC_RELEASE); }

static void watchdog_arm(unsigned seconds)
{
    uint32_t mode=watchdog[0];
    watchdog[1]=(seconds*64U<<5)|8U;
    watchdog[0]=(mode&~((1U<<3)|(1U<<6)))|0x22000005U;
    watchdog[2]=0x1971U;
    __asm__ volatile("dsb sy":::"memory");
}
int pearl_cdc_restart_guard(int howto)
{
    if(howto&(RB_HALT|RB_UPSDELAY|RB_PANIC))return 0;
    if(!worker_ready||!watchdog||!watchdog_take())return -1;
    int error=0;
    if(__atomic_load_n(&debugger_reserved,__ATOMIC_ACQUIRE))error=-1;
    else if(!__atomic_load_n(&reboot_armed,__ATOMIC_ACQUIRE)){
        if(!guard_owned&&(watchdog[0]&1U))error=-1;
        else{
            // The normal restart now owns this timer. Wi-Fi pets/stops and
            // link resets cannot cancel it; an earlier CDC deadline is kept.
            __atomic_store_n(&reboot_armed,2,__ATOMIC_RELEASE);
            guard_owned=0;
            watchdog_arm(30);
        }
    }
    watchdog_release();
    pearl_wifi_log("PEARL SHUTDOWN: restart watchdog guard rc=%d; sync/unmount deadline at most30s, next default Android\n",error);
    return error;
}
int pearl_cdc_guard_start(unsigned seconds)
{
    if(!seconds||seconds>31)return -1;
    if(!worker_ready)pearl_cdc_control_start();
    if(!worker_ready||!watchdog||!watchdog_take())return -1;
    int error=-1;
    if(!__atomic_load_n(&debugger_reserved,__ATOMIC_ACQUIRE)&&
       !__atomic_load_n(&reboot_armed,__ATOMIC_ACQUIRE)&&
       (guard_owned||!(watchdog[0]&1U))){
        if(!guard_owned)guard_mode=watchdog[0];
        watchdog_arm(seconds);guard_owned=1;
        error=(watchdog[0]&1U)?0:-1;
        if(error)guard_owned=0;
    }
    watchdog_release();
    pearl_wifi_log("YukinoXNU: WiFi scan watchdog window=%us rc=%d\n",seconds,error);
    return error;
}
void pearl_cdc_guard_pet(void)
{
    if(!watchdog||!watchdog_take())return;
    if(guard_owned&&!__atomic_load_n(&reboot_armed,__ATOMIC_ACQUIRE)){
        watchdog[2]=0x1971U;
        __asm__ volatile("dsb sy":::"memory");
    }
    watchdog_release();
}
void pearl_cdc_guard_stop(void)
{
    if(!watchdog||!watchdog_take())return;
    if(guard_owned&&!__atomic_load_n(&reboot_armed,__ATOMIC_ACQUIRE)){
        watchdog[0]=(guard_mode&~1U)|0x22000000U;
        __asm__ volatile("dsb sy":::"memory");
        guard_owned=0;
    }
    watchdog_release();
}

/* Caller is the single USB poll owner under its existing control lock. */
static void response(const struct sxnu_control_frame *frame,const char *status,const char *detail)
{
    struct sxnu_control_writer w;
    sxnu_control_writer_init(&w,(char *)reply,sizeof(reply));
    sxnu_control_reply_start(&w,control.session,frame->seq,frame->verb,status);
    sxnu_control_writer_text(&w,detail);
    reply_bytes=(unsigned)sxnu_control_reply_finish(&w);
    reply_reboot=frame->verb==SXNU_CONTROL_VERB_REBOOT&&!strcmp(status,"OK");
    reply_debugger=frame->verb==SXNU_CONTROL_VERB_DEBUGGER&&!strcmp(status,"OK");
}
void pearl_cdc_control_reset(void)
{
    /* Rotating the boot/link session invalidates an unacknowledged request. */
    uint64_t nonce=mach_absolute_time()^(uint64_t)(uintptr_t)&control;
    if(!nonce||nonce==control.session)nonce=control.session+1;
    control.session=nonce?nonce:1;control.last_seq=0;++control.generation;
    reboot_queued=0;reboot_seq=0;
    debugger_pending=0;debugger_armed=0;
    __atomic_add_fetch(&shot_generation,1,__ATOMIC_RELEASE);
    __atomic_store_n(&shot_state,0,__ATOMIC_RELEASE);
    struct sxnu_control_frame hello={.seq=0,.verb=SXNU_CONTROL_VERB_HELLO};
    response(&hello,"OK"," state=ready last_seq=0 platform=pearl default=android");
}
const unsigned char *pearl_cdc_control_reply(unsigned *bytes)
{
    if(!reply_bytes)pearl_cdc_control_reset();
    if(bytes)*bytes=reply_bytes;
    return reply;
}
const unsigned char *pearl_cdc_control_shot_reply(unsigned block,unsigned *bytes)
{
    if(bytes)*bytes=0;
    if(!bytes || block>=((PEARL_SCREEN_WIRE_BYTES+4095U)/4096U) ||
       __atomic_load_n(&shot_state,__ATOMIC_ACQUIRE)!=2)return NULL;
    unsigned offset=block*4096U;
    if(offset>=shot_bytes)return NULL;
    unsigned count=shot_bytes-offset;if(count>4096U)count=4096U;
    *bytes=count;return shot_pixels+offset;
}
static char diag_text[384];
static unsigned read_diag_one(const char *path,char *out,unsigned capacity)
{
    if(!out||capacity<2)return 0;
    vfs_context_t ctx=vfs_context_current();
    vnode_t vp=NULL;
    struct vnode_attr va;
    if(vnode_lookup(path,0,&vp,ctx))return 0;
    VATTR_INIT(&va);VATTR_WANTED(&va,va_data_size);
    if(vnode_getattr(vp,&va,ctx)){vnode_put(vp);return 0;}
    unsigned n=va.va_data_size<capacity-1?(unsigned)va.va_data_size:capacity-1;
    int resid=0;
    int error=vn_rdwr(UIO_READ,vp,out,n,0,UIO_SYSSPACE,IO_NOAUTH,
        vfs_context_ucred(ctx),&resid,current_proc());
    vnode_put(vp);
    if(error||resid)return 0;
    for(unsigned i=0;i<n;++i){
        unsigned char c=(unsigned char)out[i];
        if(c<32||c>126||c==' ')c='|';
        out[i]=(char)c;
    }
    out[n]=0;
    return n;
}
static unsigned read_diag_file(char *out,unsigned capacity)
{
    static const char *paths[] = { "/tmp/pearl-diag.txt", "/var/root/pearl-diag.txt" };
    for (unsigned i = 0; i < sizeof(paths)/sizeof(paths[0]); ++i) {
        unsigned n = read_diag_one(paths[i], out, capacity);
        if (n) return n;
    }
    return 0;
}

/* ---- Read-only diagnostics added for the SXNU1 control channel ---------- */

static int control_arg_text(const struct sxnu_control_frame *frame, char *out,
                            unsigned capacity)
{
    if (!frame || !out || capacity < 2 || !frame->arg_bytes) return 0;
    unsigned n = frame->arg_bytes < (size_t)capacity - 1 ?
                 (unsigned)frame->arg_bytes : capacity - 1;
    memcpy(out, frame->args, n);
    out[n] = 0;
    return 1;
}

static int control_parse_u64(const char *text, uint64_t *value)
{
    uint64_t result = 0;
    unsigned digits = 0;
    if (!text || !value) return 0;
    while (*text == ' ') text++;
    if (text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) text += 2;
    while (*text) {
        int digit = sxnu_control_hex_value((uint8_t)*text);
        if (digit < 0 || digits++ >= 16) return 0;
        result = (result << 4) | (unsigned)digit;
        text++;
    }
    if (!digits) return 0;
    *value = result;
    return 1;
}

static int control_stat(const char *path, char *out, unsigned capacity)
{
    vfs_context_t ctx = vfs_context_current();
    vnode_t vp = NULL;
    struct vnode_attr va;
    if (vnode_lookup(path, 0, &vp, ctx)) return -1;
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_data_size);
    VATTR_WANTED(&va, va_mode);
    VATTR_WANTED(&va, va_type);
    int error = vnode_getattr(vp, &va, ctx);
    vnode_put(vp);
    if (error) return -1;
    snprintf(out, capacity, " state=ready size=%llu mode=%o type=%d",
             (unsigned long long)va.va_data_size, (unsigned)(va.va_mode & 07777),
             (int)va.va_type);
    return 0;
}

static int control_append_hex(char *out,unsigned capacity,unsigned used,
                              const unsigned char *data,unsigned length)
{
    static const char hex[]="0123456789abcdef";
    if(used>=capacity || length>(capacity-used-1)/2)return -1;
    for(unsigned i=0;i<length;++i){
        out[used++]=hex[data[i]>>4];
        out[used++]=hex[data[i]&15];
    }
    out[used]=0;
    return 0;
}

static const char *control_panicdump(const struct sxnu_control_frame *frame,
                                   char *out,unsigned capacity)
{
    char args[40];
    uint64_t offset=0,length=0;
    if(frame->arg_bytes){
        if(!control_arg_text(frame,args,sizeof(args)))return " state=args";
        if(strcmp(args,"info")){
            if(strncmp(args,"log ",4))return " state=args";
            char *separator=strchr(args+4,' ');
            if(!separator)return " state=args";
            *separator++=0;
            if(!control_parse_u64(args+4,&offset)||!control_parse_u64(separator,&length)||
               !length||length>128)return " state=args";
        }
    }
    DTEntry node;
    const void *log;
    unsigned bytes;
    if(SecureDTLookupEntry(NULL,"/yukino-wifi-memory",&node)!=kSuccess ||
       SecureDTGetProperty(node,"previous-pstore-tail",&log,&bytes)!=kSuccess ||
       !bytes||bytes>4096U)return " state=nolog";
    if(!length){
        snprintf(out,capacity," state=ready source=previous-pstore bytes=%u",bytes);
        return NULL;
    }
    if(offset>=bytes)return " state=eof";
    unsigned count=length>bytes-offset ? bytes-(unsigned)offset : (unsigned)length;
    unsigned used=(unsigned)snprintf(out,capacity," state=ready source=previous-pstore bytes=%u off=%llu len=%u data=",
        bytes,(unsigned long long)offset,count);
    if(control_append_hex(out,capacity,used,(const unsigned char *)log+offset,count))return " state=range";
    return NULL;
}

static int control_readfile(const char *path, uint64_t offset, uint64_t length,
                            char *out, unsigned capacity)
{
    unsigned char data[128];
    vfs_context_t ctx = vfs_context_current();
    vnode_t vp = NULL;
    struct vnode_attr va;
    if (!length || length > sizeof(data)) return -1;
    if (vnode_lookup(path, 0, &vp, ctx)) return -2;
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_data_size);
    if (vnode_getattr(vp, &va, ctx) || offset > (uint64_t)va.va_data_size) {
        vnode_put(vp);
        return -3;
    }
    uint64_t remaining = (uint64_t)va.va_data_size - offset;
    unsigned want = length < remaining ? (unsigned)length : (unsigned)remaining;
    if (!want) { vnode_put(vp); return -4; }
    int resid = 0;
    int error = vn_rdwr(UIO_READ, vp, (caddr_t)data, (int)want, (off_t)offset,
                        UIO_SYSSPACE, IO_NOAUTH, vfs_context_ucred(ctx),
                        &resid, current_proc());
    vnode_put(vp);
    if (error || resid < 0 || (unsigned)resid > want) return -5;
    unsigned got = want - (unsigned)resid;
    unsigned used = (unsigned)snprintf(out, capacity,
        " state=ready size=%llu off=%llu len=%u data=",
        (unsigned long long)va.va_data_size, (unsigned long long)offset, got);
    return control_append_hex(out,capacity,used,data,got) ? -6 : 0;
}

int pearl_cdc_control_request(const void *data,unsigned bytes)
{
    if(!data||!bytes||bytes>SXNU_CONTROL_FRAME_BYTES)return -1;
    const char *line=data;
    if(line[bytes-1]=='\n')--bytes;
    struct sxnu_control_frame frame;
    if(!sxnu_control_parse(line,bytes,&frame))return -1;
    enum sxnu_control_verb verb=sxnu_control_accept(&control,&frame);
    if(verb==SXNU_CONTROL_VERB_INVALID)return -1;
    const char *status="OK",*detail=" state=ready platform=pearl default=android";
    unsigned queue=0,queue_shot=0,queue_debugger=0,input_layer=0;
    char hello[448];
    if(verb==SXNU_CONTROL_VERB_HELLO){
        snprintf(hello,sizeof(hello)," state=ready last_seq=%u platform=pearl default=android",control.last_seq);
        detail=hello;
    }else if(verb==SXNU_CONTROL_VERB_SCREENSHOT){
        int valid_args = !frame.arg_bytes;
        if (frame.arg_bytes == 6 && !memcmp(frame.args,"input",5) &&
            frame.args[5] >= '0' && frame.args[5] <= '3') {
            valid_args=1;input_layer=(unsigned)(frame.args[5]-'0')+1;
        }
        if(!valid_args){status="ERR";detail=" state=args";}
        else if(!shot_ready){status="ERR";detail=" state=nohook";}
        else if(__atomic_load_n(&reboot_armed,__ATOMIC_ACQUIRE)||
           __atomic_load_n(&shot_state,__ATOMIC_ACQUIRE)==1 ||
           __atomic_load_n(&shot_worker,__ATOMIC_ACQUIRE)){
            status="ERR";detail=" state=busy";
        }else{queue_shot=1;detail=" state=queued format=rgb888z";}
    }else if(verb==SXNU_CONTROL_VERB_SHOTNEXT){
        unsigned state=__atomic_load_n(&shot_state,__ATOMIC_ACQUIRE);
        if(state==1)detail=" state=pending";
        else if(state!=2){status="ERR";detail=state==3?" state=capture-failed":" state=no-capture";}
        else{
            snprintf(hello,sizeof(hello)," state=ready format=rgb888z width=%u height=%u total=%u raw=%u off=%u image_crc=%08x raw_crc=%08x block=4096",
                shot_width,shot_height,shot_bytes,shot_raw_bytes,shot_off,shot_crc,shot_raw_crc);
            detail=hello;
        }
    }else if(verb==SXNU_CONTROL_VERB_STATUS){
        snprintf(hello,sizeof(hello)," state=ready platform=pearl default=android progress=%016llx",pearl_wifi_progress_get());
        detail=hello;
    }else if(verb==SXNU_CONTROL_VERB_DIAG){
        unsigned n=read_diag_file(diag_text,sizeof(diag_text));
        if(n)detail=diag_text;
        else{status="ERR";detail=" state=nofile";}
    }else if(verb==SXNU_CONTROL_VERB_REBOOT){
        if(!worker_ready||!watchdog){status="ERR";detail=" state=nohook";}
        else if(reboot_queued||debugger_armed||debugger_pending||
           __atomic_load_n(&debugger_reserved,__ATOMIC_ACQUIRE)||__atomic_load_n(&reboot_armed,__ATOMIC_ACQUIRE)){
            status="ERR";detail=" state=busy";
        }else{detail=" state=queued platform=pearl default=android watchdog_seconds=8";queue=1;}
    }else if(verb==SXNU_CONTROL_VERB_DEBUGGER){
        if(frame.arg_bytes){status="ERR";detail=" state=args";}
        else if(!pearl_usb_kdp_available()){
            snprintf(hello,sizeof(hello)," state=disabled bits=%x debug=%x",
                pearl_usb_kdp_debug_state(),debug_boot_arg);
            status="ERR";detail=hello;
        }
        else if(debugger_pending||debugger_armed||reboot_queued||__atomic_load_n(&reboot_armed,__ATOMIC_ACQUIRE)){
            status="ERR";detail=" state=busy";
        }else{detail=" state=entering framing=kdpf version=1";queue_debugger=1;}
    }else if(verb==SXNU_CONTROL_VERB_SYSCTL){
        char name[16];
        if(!control_arg_text(&frame,name,sizeof(name))||strcmp(name,"hw.memsize")){
            status="ERR";detail=" state=args";
        }else{
            uint64_t bytes=max_mem_actual;
            unsigned char word[8];
            for(unsigned i=0;i<sizeof(word);++i)word[i]=(unsigned char)(bytes>>(i*8));
            unsigned used=(unsigned)snprintf(hello,sizeof(hello)," state=ready bytes=%llu data=",(unsigned long long)bytes);
            (void)control_append_hex(hello,sizeof(hello),used,word,sizeof(word));
            detail=hello;
        }
    }else if(verb==SXNU_CONTROL_VERB_PANICDUMP){
        detail=control_panicdump(&frame,hello,sizeof(hello));
        if(detail)status="ERR";
        else detail=hello;
    }else if(verb==SXNU_CONTROL_VERB_BOOTARGS){
        char *args=PE_boot_args();
        snprintf(hello,sizeof(hello)," state=ready args=%.*s",
                 (int)sizeof(hello)-64,args?args:"");
        detail=hello;
    }else if(verb==SXNU_CONTROL_VERB_VERSION){
        snprintf(hello,sizeof(hello)," state=ready version=%s",version);
        detail=hello;
    }else if(verb==SXNU_CONTROL_VERB_UPTIME){
        uint64_t now=mach_absolute_time(),ns=0;
        absolutetime_to_nanoseconds(now,&ns);
        snprintf(hello,sizeof(hello)," state=ready ticks=%llu ns=%llu",
                 (unsigned long long)now,(unsigned long long)ns);
        detail=hello;
    }else if(verb==SXNU_CONTROL_VERB_STAT){
        char path[160];
        if(!control_arg_text(&frame,path,sizeof(path))){status="ERR";detail=" state=args";}
        else if(control_stat(path,hello,sizeof(hello))){status="ERR";detail=" state=notfound";}
        else detail=hello;
    }else if(verb==SXNU_CONTROL_VERB_READFILE){
        char text[160],*path=text,*off_text=NULL,*len_text=NULL;
        if(!control_arg_text(&frame,text,sizeof(text))){status="ERR";detail=" state=args";}
        else{
            char *last=strrchr(text,' ');
            if(last){*last=0;len_text=last+1;
                char *prev=strrchr(text,' ');
                if(prev){*prev=0;off_text=prev+1;}
            }
            uint64_t off=0,len=0;
            if(!len_text||!off_text||!control_parse_u64(off_text,&off)||
               !control_parse_u64(len_text,&len)){status="ERR";detail=" state=args";}
            else{
                int error=control_readfile(path,off,len,hello,sizeof(hello));
                if(error==-2){status="ERR";detail=" state=notfound";}
                else if(error==-3){status="ERR";detail=" state=range";}
                else if(error==-4){status="ERR";detail=" state=eof";}
                else if(error){status="ERR";detail=" state=read";}
                else detail=hello;
            }
        }
    }else if(verb==SXNU_CONTROL_VERB_FLIPNOW||verb==SXNU_CONTROL_VERB_DISPREGS){
        struct pearl_display_stats stats;
        char argument[16]={0};
        if(frame.arg_bytes && (frame.arg_bytes>=sizeof(argument) ||
           !control_arg_text(&frame,argument,sizeof(argument)) ||
           verb!=SXNU_CONTROL_VERB_DISPREGS ||
           (strcmp(argument,"pace") && strcmp(argument,"blit")))){
            status="ERR";detail=" state=args";
        }else if(pearl_display_stats(&stats)){status="ERR";detail=" state=nodisplay";}
        else if(!strcmp(argument,"pace")){
            snprintf(hello,sizeof(hello),
                " state=ready swaps=%llu gpu_waits=%llu cpu_frames=%llu flips=%llu refused=%llu recoveries=%llu vsync=%llu vskip=%llu",
                (unsigned long long)stats.swaps,(unsigned long long)stats.gpu_waits,
                (unsigned long long)stats.cpu_frames,(unsigned long long)stats.flips,
                (unsigned long long)stats.fails,(unsigned long long)stats.recoveries,
                (unsigned long long)stats.vsync_count,(unsigned long long)stats.vsync_skipped);
            detail=hello;
        }
        else if(!strcmp(argument,"blit")){
            snprintf(hello,sizeof(hello),
                " state=ready jobs=%llu blit_ns=%llu blit_max_us=%llu tail_ns=%llu tail_max_us=%llu flush_ns=%llu flush_max_us=%llu slice_max_us=%llu",
                (unsigned long long)stats.blit_jobs,
                (unsigned long long)stats.blit_ns,
                (unsigned long long)(stats.blit_max_ns/1000),
                (unsigned long long)stats.blit_tail_ns,
                (unsigned long long)(stats.blit_tail_max_ns/1000),
                (unsigned long long)stats.flush_ns,
                (unsigned long long)(stats.flush_max_ns/1000),
                (unsigned long long)(stats.blit_slice_max_ns/1000));
            detail=hello;
        }
        else{
            uint64_t flips=stats.flips?stats.flips:1;
            snprintf(hello,sizeof(hello),
                " state=ready flips=%llu refused=%llu recoveries=%llu pending_us=%llu confirm_us=%llu wait_max_us=%llu gen=%llu frames=%llu vblank_copies=%llu fallbacks=%llu drops=%llu overruns=%llu vsync=%llu vskip=%llu vgap_us=%llu vlate_us=%llu",
                (unsigned long long)stats.flips,(unsigned long long)stats.fails,
                (unsigned long long)stats.recoveries,
                (unsigned long long)(stats.pending_ns/flips/1000),
                (unsigned long long)(stats.confirm_ns/flips/1000),
                (unsigned long long)(stats.max_wait_ns/1000),
                (unsigned long long)stats.generation,
                (unsigned long long)stats.frames,
                (unsigned long long)stats.vblank_copies,
                (unsigned long long)stats.vblank_fallbacks,
                (unsigned long long)stats.vblank_drops,
                (unsigned long long)stats.vblank_overruns,
                (unsigned long long)stats.vsync_count,
                (unsigned long long)stats.vsync_skipped,
                (unsigned long long)(stats.vsync_max_gap_ns/1000),
                (unsigned long long)(stats.vsync_max_late_ns/1000));
            detail=hello;
        }
    }else if(verb!=SXNU_CONTROL_VERB_PING&&verb!=SXNU_CONTROL_VERB_STATUS){
        status="ERR";detail=" state=unsupported";
    }
    response(&frame,status,detail);
    if(!reply_bytes||!sxnu_control_commit(&control,&frame,verb))return -1;
    if(queue){reboot_seq=frame.seq;reboot_queued=1;}
    debugger_pending=queue_debugger;
    if(queue_debugger)debugger_seq=frame.seq;
    if(queue_shot){
        shot_input_layer=input_layer;
        shot_tries=0;
        __atomic_add_fetch(&shot_generation,1,__ATOMIC_RELEASE);
        __atomic_store_n(&shot_state,1,__ATOMIC_RELEASE);
    }
    return 0;
}
void pearl_cdc_control_reply_complete(void)
{
    /* A complete EP0 IN response and status handshake precede any reset.
     * A newer command cannot acknowledge the older REBOOT response. */
    if(reply_reboot&&reboot_queued&&control.last_seq==reboot_seq){
        reboot_queued=0;
        __atomic_store_n(&reboot_armed,1,__ATOMIC_RELEASE);
    }
    if(reply_debugger&&debugger_pending&&control.last_seq==debugger_seq){
        debugger_pending=0;
        debugger_armed=1;
    }
}
int pearl_cdc_control_take_debugger(void)
{
    unsigned armed=debugger_armed;
    debugger_armed=0;
    return armed!=0;
}
static voidpf shot_zalloc(voidpf opaque,uInt items,uInt size)
{
    (void)opaque;
    if(!items||!size||items>SIZE_MAX/size)return NULL;
    size_t bytes=(size_t)items*size;
    if(bytes>1024*1024)return NULL;
    size_t total=bytes+2*sizeof(size_t);
    size_t *header=kalloc_data(total,Z_WAITOK|Z_ZERO);
    if(!header)return NULL;
    header[0]=total;return header+2;
}
static void shot_zfree(voidpf opaque,voidpf pointer)
{
    (void)opaque;if(!pointer)return;
    size_t *header=(size_t *)pointer-2;kfree_data(header,header[0]);
}
static int shot_compress(unsigned raw_bytes)
{
    z_stream stream={};stream.zalloc=shot_zalloc;stream.zfree=shot_zfree;
    int error=deflateInit(&stream,3);
    if(error!=Z_OK)return -1;
    stream.next_in=shot_raw;stream.avail_in=raw_bytes;
    stream.next_out=shot_pixels;stream.avail_out=PEARL_SCREEN_WIRE_BYTES;
    error=deflate(&stream,Z_FINISH);
    if(error==Z_STREAM_END && stream.total_out<=PEARL_SCREEN_WIRE_BYTES){
        shot_bytes=(unsigned)stream.total_out;
        shot_crc=(unsigned)crc32(0,shot_pixels,shot_bytes);
        shot_raw_crc=(unsigned)crc32(0,shot_raw,raw_bytes);
    }
    deflateEnd(&stream);return error==Z_STREAM_END?0:-1;
}
static void screenshot_poll(void)
{
    if(!__atomic_load_n(&reboot_armed,__ATOMIC_ACQUIRE) &&
       __atomic_load_n(&shot_state,__ATOMIC_ACQUIRE)==1){
        __atomic_store_n(&shot_worker,1,__ATOMIC_RELEASE);
        unsigned generation=__atomic_load_n(&shot_generation,__ATOMIC_ACQUIRE);
        if(!shot_pixels)shot_pixels=kalloc_data(PEARL_SCREEN_WIRE_BYTES,Z_WAITOK);
        if(!shot_raw)shot_raw=kalloc_data(PEARL_SCREEN_BYTES,Z_WAITOK);
        unsigned width=0,height=0,off=0;
        unsigned input_layer=shot_input_layer;
        int error=-1;
        if (shot_pixels && shot_raw) {
            error=input_layer ? pearl_screen_capture_input(shot_raw,PEARL_SCREEN_BYTES,
                &width,&height,&off,input_layer-1) :
                pearl_screen_capture(shot_raw,PEARL_SCREEN_BYTES,&width,&height,&off);
        }
        if(generation==__atomic_load_n(&shot_generation,__ATOMIC_ACQUIRE) &&
           __atomic_load_n(&shot_state,__ATOMIC_ACQUIRE)==1){
            if(!error && width && height && (uint64_t)width*height*3<=PEARL_SCREEN_BYTES){
                shot_width=width;shot_height=height;shot_off=off;shot_raw_bytes=width*height*3;
                error=shot_compress(shot_raw_bytes);
                if(generation==__atomic_load_n(&shot_generation,__ATOMIC_ACQUIRE))
                    __atomic_store_n(&shot_state,error?3:2,__ATOMIC_RELEASE);
            }else if(++shot_tries==50)__atomic_store_n(&shot_state,3,__ATOMIC_RELEASE);
        }
        __atomic_store_n(&shot_worker,0,__ATOMIC_RELEASE);
    }
    if(__atomic_load_n(&shot_state,__ATOMIC_ACQUIRE)!=1 && shot_raw){
        kfree_data(shot_raw,PEARL_SCREEN_BYTES);shot_raw=NULL;
    }
    /* The bounded compressed buffer stays allocated after capture so a
     * repeated/aborted EP0 block read never refers to retired memory. */
}
static void screen_worker(__unused void *arg,__unused wait_result_t result)
{ for(;;){screenshot_poll();IOSleep(20);} }
static void reboot_worker(__unused void *arg,__unused wait_result_t result)
{
    unsigned observer_ticks=0;
    for(;;){
        if(++observer_ticks==50){
            observer_ticks=0;
            if(watchdog_take()){
                unsigned scan=guard_owned;
                watchdog_release();
                if(scan)pearl_wifi_log("YukinoXNU: WiFi observer progress=%016llx\n",pearl_wifi_progress_get());
            }
        }
        if(__atomic_load_n(&reboot_armed,__ATOMIC_ACQUIRE)==1&&watchdog_take()){
            __atomic_store_n(&reboot_armed,2,__ATOMIC_RELEASE);
            guard_owned=0;
            /* MT6895 current-boot watchdog@1c007000. Linux mtk_wdt.c:
             * 64 ticks/second, LENGTH key8, restart1971, MODE key22000000.
             * Clear IRQ/dual mode and enable external reset. The timeout
             * remains active if normal sync/unmount or PSCI stops making
             * progress. No Qualcomm PSCI callback is installed here. */
            watchdog_arm(8);
            watchdog_release();
            pearl_wifi_log("PEARL CONTROL: normal shutdown, MTK watchdog fallback in8s; next default Android\n");
            int error=reboot_kernel(0,NULL);
            pearl_wifi_log("PEARL CONTROL: shutdown returned rc=%d; awaiting watchdog reset\n",error);
            for(;;)IOSleep(100);
        }
        IOSleep(20);
    }
}
void pearl_cdc_control_start(void)
{
    if(worker_ready)return;
    DTEntry node;const void *value;unsigned bytes;uint64_t range[2];
    if(SecureDTLookupEntry(NULL,"/yukino-power",&node)!=kSuccess||
       SecureDTGetProperty(node,"watchdog-registers",&value,&bytes)!=kSuccess||bytes!=sizeof(range))return;
    memcpy(range,value,sizeof(range));
    if(range[0]!=0x1c007000ULL||range[1]!=0x100ULL)return;
    watchdog=(volatile uint32_t *)ml_io_map((vm_offset_t)range[0],(vm_size_t)range[1]);
    if(!watchdog||watchdog[0]==UINT32_MAX){watchdog=NULL;return;}
    thread_t thread;
    if(kernel_thread_start(reboot_worker,NULL,&thread)==KERN_SUCCESS){
        thread_deallocate(thread);worker_ready=1;
        thread_t screen_thread;
        if(kernel_thread_start(screen_worker,NULL,&screen_thread)==KERN_SUCCESS){
            thread_deallocate(screen_thread);shot_ready=1;
        }
        /* LK copied this before binding/clearing its new ramoops log. Copy
         * the bounded previous tail to CDC RAM, without re-appending it to
         * pstore or touching storage. This survives a USB-only log stall. */
        DTEntry previous_node;const void *previous;unsigned previous_bytes;
        if(SecureDTLookupEntry(NULL,"/yukino-wifi-memory",&previous_node)==kSuccess &&
           SecureDTGetProperty(previous_node,"previous-pstore-tail",&previous,&previous_bytes)==kSuccess &&
           previous_bytes && previous_bytes<=4096U){
            static const char banner[]="\nPEARL PREVIOUS PSTORE BEGIN\n";
            static const char end[]="\nPEARL PREVIOUS PSTORE END\n";
            pearl_usb_console_write(banner,sizeof(banner)-1);
            pearl_usb_console_write(previous,(int)previous_bytes);
            pearl_usb_console_write(end,sizeof(end)-1);
        }
        pearl_wifi_log("PEARL CONTROL: SXNU1 on CDC device EP0, MTK watchdog reset worker ready\n");
        pearl_ui_inventory_start();
    }
}
