/* SPDX-License-Identifier: MIT */
/* Read-only, bounded UI/storage evidence on a separate normal thread. No
 * filesystem operation runs in the USB owner, a device lock, or reset path. */
#include <lk/pearl_wifi_checkpoint.h>
#include <libkern/libkern.h>
#include <libkern/crypto/sha2.h>
struct nameidata;
#include <sys/vnode.h>
#include <sys/mount.h>
#include <sys/fcntl.h>
#include <sys/uio.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <IOKit/IOLib.h>

void pearl_ui_inventory_start(void);
extern int yukino_storage_capacity(uint64_t *);
extern void thread_terminate_self(void);
static unsigned inventory_started;

static int contains(const unsigned char *p,unsigned bytes,const char *word)
{
    unsigned n=(unsigned)strlen(word);
    for(unsigned i=0;n<=bytes&&i<=bytes-n;++i)if(!memcmp(p+i,word,n))return 1;
    return 0;
}
static void inspect(const char *path,unsigned kind)
{
    vfs_context_t ctx=vfs_context_current();vnode_t node=NULL;
    int error=vnode_open(path,O_RDONLY|O_NOFOLLOW,0,0,&node,ctx);
    if(error){pearl_wifi_log("PEARL UI: file=%s open_rc=%d\n",path,error);return;}
    struct vnode_attr attr;VATTR_INIT(&attr);
    VATTR_WANTED(&attr,va_data_size);VATTR_WANTED(&attr,va_uid);VATTR_WANTED(&attr,va_mode);
    error=vnode_getattr(node,&attr,ctx);
    if(!error)pearl_wifi_log("PEARL UI: file=%s bytes=%llu uid=%u mode=%o\n",
        path,(unsigned long long)attr.va_data_size,(unsigned)attr.va_uid,(unsigned)attr.va_mode);
    if(error||vnode_vtype(node)!=VREG)goto done;
    if(kind==1&&attr.va_data_size<=1024*1024){
        unsigned char chunk[4096+64],digest[32];unsigned keep=0,media=0,poster=0,paper=0;
        SHA256_CTX hash;SHA256_Init(&hash);uint64_t at=0;
        while(at<attr.va_data_size){
            unsigned n=(unsigned)(attr.va_data_size-at);if(n>4096)n=4096;
            int residual=0;
            error=vn_rdwr(UIO_READ,node,(caddr_t)chunk+keep,(int)n,(off_t)at,UIO_SYSSPACE,0,
                vfs_context_ucred(ctx),&residual,NULL);
            if(error||residual<0||(unsigned)residual>n)break;
            unsigned got=n-(unsigned)residual;if(!got)break;
            SHA256_Update(&hash,chunk+keep,got);
            media|=contains(chunk,keep+got,"libpearl-wallpaper-h20.dylib");
            poster|=contains(chunk,keep+got,"PosterBoard");paper|=contains(chunk,keep+got,"PaperBoard");
            unsigned span=keep+got;keep=span<64?span:64;memmove(chunk,chunk+span-keep,keep);at+=got;
        }
        if(!error&&at==attr.va_data_size){
            SHA256_Final(digest,&hash);char hex[65];
            for(unsigned i=0;i<32;++i)snprintf(hex+2*i,3,"%02x",digest[i]);
            pearl_wifi_log("PEARL UI: launchd-cache sha256=%s h20=%u PosterBoard=%u PaperBoard=%u\n",
                hex,media,poster,paper);
        }
    }else if(kind==2){
        char text[4097];unsigned n=attr.va_data_size<4096?(unsigned)attr.va_data_size:4096;
        int residual=0;
        error=vn_rdwr(UIO_READ,node,text,(int)n,(off_t)(attr.va_data_size-n),UIO_SYSSPACE,0,
            vfs_context_ucred(ctx),&residual,NULL);
        if(!error&&residual>=0&&(unsigned)residual<=n){
            n-=(unsigned)residual;text[n]=0;
            unsigned lines=0;char *p=text;
            while(*p&&lines++<32){
                char *end=strchr(p,'\n');if(end)*end=0;
                pearl_wifi_log("PEARL UI: evidence %.350s\n",p);
                if(!end)break;p=end+1;
            }
        }
    }
done:
    (void)vnode_close(node,O_RDONLY,ctx);vnode_put(node);
}
static void inventory_worker(__unused void *arg,__unused wait_result_t result)
{
    IOSleep(15000);
    for(unsigned round=0;round<20;++round){
        vnode_t root=vfs_rootvnode();
        if(root){
            mount_t mount=vnode_mount(root);vfs_context_t ctx=vfs_context_current();
            int error=vfs_update_vfsstat(mount,ctx,VFS_KERNEL_EVENT);
            const struct vfsstatfs *s=vfs_statfs(mount);uint64_t capacity=0;
            (void)yukino_storage_capacity(&capacity);
            pearl_wifi_log("PEARL UI: root fs=%s total=%llu free=%llu rw=%u device=%llu stat_rc=%d\n",
                s->f_fstypename,(unsigned long long)s->f_blocks*s->f_bsize,
                (unsigned long long)s->f_bavail*s->f_bsize,!(vfs_flags(mount)&MNT_RDONLY),
                (unsigned long long)capacity,error);
            vnode_put(root);
        }
        inspect("/System/Library/xpc/launchd.plist",1);
        inspect("/usr/lib/pearl/libpearl-wallpaper-h20.dylib",0);
        inspect("/private/var/tmp/PearlWallpaper-PosterBoard-h20.log",2);
        inspect("/private/var/tmp/PearlWallpaper-PaperBoard-h20.log",2);
        inspect("/private/var/tmp/PearlWallpaper-media-h20.log",2);
        if(!round){inspect("/usr/bin/apt",0);inspect("/usr/bin/dpkg",0);inspect("/var/jb",0);}
        if(round+1<20)IOSleep(30000);
    }
    thread_terminate_self();
}
void pearl_ui_inventory_start(void)
{
    int enabled=0;
    if(!PE_parse_boot_argn("pearl-ui-inventory",&enabled,sizeof(enabled))||enabled!=1)return;
    unsigned empty=0;
    if(!__atomic_compare_exchange_n(&inventory_started,&empty,1,0,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))return;
    thread_t thread;
    if(kernel_thread_start(inventory_worker,NULL,&thread)==KERN_SUCCESS)thread_deallocate(thread);
}
