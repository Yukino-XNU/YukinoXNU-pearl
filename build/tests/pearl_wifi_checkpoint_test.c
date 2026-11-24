/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#define USB_CONSOLE_RING_SIZE 16384U
#define USB_RAW_TEXT_SIZE 32768U
#define USB_RAW_LOG_AREA (USB_RAW_TEXT_SIZE+4096U)
#define USB_RAW_LOG_MAGIC "YUKILOG1"
#define LCK_GRP_DECLARE(name,label) int name __attribute__((unused))
#define LCK_MTX_DECLARE(name,group) pthread_mutex_t name=PTHREAD_MUTEX_INITIALIZER
#define lck_mtx_lock(m) assert(!pthread_mutex_lock(m))
#define lck_mtx_unlock(m) assert(!pthread_mutex_unlock(m))
struct usb_raw_log_header {char magic[8];uint32_t version,size;uint64_t committed,write_pos;};
static char usb_console_ring[USB_CONSOLE_RING_SIZE];
static uint64_t usb_console_committed;
static struct {unsigned raw_header_loaded,raw_valid;uint64_t raw_write_pos,raw_committed;} usb;
static unsigned char disk[USB_RAW_LOG_AREA+128];
static unsigned writes,fail_write,capacity_error;
static uint64_t capacity=0x10000000;
static int yukino_storage_capacity(uint64_t *out){*out=capacity;return capacity_error?-1:0;}
static int yukino_storage_raw_read(uint64_t,void *,uint32_t);
static int yukino_storage_raw_write(uint64_t,const void *,uint32_t);
static void pearl_usb_console_write(const char *p,int n){
    assert(n>0&&n<256);uint64_t at=usb_console_committed;
    for(int i=0;i<n;++i)usb_console_ring[(at+(unsigned)i)%USB_CONSOLE_RING_SIZE]=p[i];
    __atomic_store_n(&usb_console_committed,at+(unsigned)n,__ATOMIC_RELEASE);
}
/* ACTUAL_RAW_CHECKPOINT */
static void check_lock(void){assert(pthread_mutex_trylock(&usb_raw_log_lock)==EBUSY);}
static int yukino_storage_raw_read(uint64_t address,void *out,uint32_t n)
{
    check_lock();assert(address==capacity-USB_RAW_LOG_AREA&&n==sizeof(struct usb_raw_log_header));
    memcpy(out,disk+64,n);return 0;
}
static int yukino_storage_raw_write(uint64_t address,const void *data,uint32_t n)
{
    check_lock();uint64_t base=capacity-USB_RAW_LOG_AREA;
    assert(address>=base&&n&&n<=4096&&address-base+n<=USB_RAW_LOG_AREA);
    if(++writes==fail_write)return -1;
    memcpy(disk+64+address-base,data,n);return 0;
}
static unsigned char pattern(uint64_t n){return (unsigned char)((n*13)^(n>>8)^0x69);}
static void append(unsigned n)
{
    uint64_t start=usb_console_committed;
    for(unsigned i=0;i<n;++i)usb_console_ring[(start+i)%USB_CONSOLE_RING_SIZE]=(char)pattern(start+i);
    __atomic_store_n(&usb_console_committed,start+n,__ATOMIC_RELEASE);
}
static void validate(void)
{
    struct usb_raw_log_header h;memcpy(&h,disk+64,sizeof(h));
    assert(!memcmp(h.magic,USB_RAW_LOG_MAGIC,8)&&h.version==1&&h.size==USB_RAW_TEXT_SIZE);
    assert(h.committed==usb_console_committed);
    unsigned n=h.committed>USB_CONSOLE_RING_SIZE?USB_CONSOLE_RING_SIZE:(unsigned)h.committed;
    for(unsigned i=0;i<n;++i){uint64_t off=(h.write_pos+USB_RAW_TEXT_SIZE-n+i)%USB_RAW_TEXT_SIZE;
        assert(disk[64+4096+off]==pattern(h.committed-n+i));}
    for(unsigned i=0;i<64;++i)assert(disk[i]==0xa5&&disk[64+USB_RAW_LOG_AREA+i]==0xa5);
}
static void reset(void)
{
    memset(&usb,0,sizeof(usb));memset(disk,0xa5,sizeof(disk));
    usb_console_committed=writes=fail_write=capacity_error=0;
}
static void *parallel_checkpoint(void *unused)
{(void)unused;for(unsigned i=0;i<100;++i){if(i&1)assert(!pearl_usb_log_checkpoint());else usb_log_raw_sync();}return NULL;}
int main(void)
{
    reset();
    assert(pearl_usb_log_checkpoint_line(NULL)==0&&!writes&&!usb_console_committed);
    assert(pearl_usb_log_checkpoint_line("")==0&&!writes&&!usb_console_committed);
    char long_line[257];memset(long_line,'a',256);long_line[256]=0;
    assert(pearl_usb_log_checkpoint_line(long_line)==0&&!writes&&!usb_console_committed);
    const char line[]="WiFi W4 checkpoint=before-primary-power\n";
    assert(!pearl_usb_log_checkpoint_line(line));
    assert(!writes&&usb_console_committed==strlen(line)&&!memcmp(usb_console_ring,line,strlen(line)));
    assert(!pearl_usb_log_checkpoint()); /* Only the explicit flush touches storage. */
    struct usb_raw_log_header h;memcpy(&h,disk+64,sizeof(h));
    assert(h.committed==strlen(line)&&!memcmp(disk+64+4096,line,strlen(line)));
    reset();capacity_error=1;append(20);assert(pearl_usb_log_checkpoint()==-1&&!writes);
    reset();append(1000);assert(!pearl_usb_log_checkpoint());validate();
    unsigned before=writes;assert(!pearl_usb_log_checkpoint()&&writes==before);
    for(unsigned i=0;i<16;++i){append(3000);assert(!pearl_usb_log_checkpoint());validate();}
    /* Memory-ring truncation: copy only the newest retained bytes. */
    append(USB_CONSOLE_RING_SIZE+1000);assert(!pearl_usb_log_checkpoint());validate();
    for(unsigned fail=1;fail<=4;++fail){
        reset();append(500);assert(!pearl_usb_log_checkpoint());
        uint64_t saved_committed=usb.raw_committed,saved_pos=usb.raw_write_pos;
        writes=0;append(10000);fail_write=fail;
        assert(pearl_usb_log_checkpoint()==-1&&usb.raw_committed==saved_committed&&usb.raw_write_pos==saved_pos);
        fail_write=0;assert(!pearl_usb_log_checkpoint());validate();
    }
    reset();append(10000);
    pthread_t threads[8];
    for(unsigned i=0;i<8;++i)assert(!pthread_create(&threads[i],NULL,parallel_checkpoint,NULL));
    for(unsigned i=0;i<8;++i)assert(!pthread_join(threads[i],NULL));
    validate();assert(writes==4);
    puts("PASS: actual raw checkpoint; wrap/truncation/idempotence; body/header I/O failure and retry;8 concurrent callers serialized; no writes outside log reservation");
}
