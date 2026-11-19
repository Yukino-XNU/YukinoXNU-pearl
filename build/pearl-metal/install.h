/* SPDX-License-Identifier: MIT */
/* Finite root registrar only; no accelerator publication here. */
#pragma once
#include <dlfcn.h>
#include <stdlib.h>
#if PEARL_METAL_HAS_BUNDLE
#if defined(__APPLE__)
#include <CommonCrypto/CommonDigest.h>
/* Read a bounded, root-owned executable without following links. An optional
 * snapshot supplies rollback bytes; every path is checked before mutation. */
static int metal_read_file(const char *path,unsigned char **contents,struct stat *st,unsigned char digest[32]){
 if(contents)*contents=NULL;
 int fd=open(path,O_RDONLY|O_NOFOLLOW);
 if(fd<0)return errno==ENOENT?0:-1;
 int okay=!fstat(fd,st)&&S_ISREG(st->st_mode)&&st->st_uid==0&&st->st_gid==0&&
   (st->st_mode&07777)==0755&&st->st_size>0&&st->st_size<=24*1024*1024;
 unsigned char *copy=okay&&contents?(unsigned char *)malloc((size_t)st->st_size):NULL;
 if(okay&&contents&&!copy)okay=0;
 CC_SHA256_CTX hash;CC_SHA256_Init(&hash);
 unsigned char buffer[4096];size_t total=0;
 while(okay&&total<(size_t)st->st_size){
  size_t n=(size_t)st->st_size-total;if(n>sizeof buffer)n=sizeof buffer;
  unsigned char *out=copy?copy+total:buffer;
  ssize_t count=read(fd,out,n);
  if(count<0&&errno==EINTR)continue;
  if(count<=0){okay=0;break;}
  CC_SHA256_Update(&hash,out,(CC_LONG)count);total+=(size_t)count;
 }
 struct stat after;unsigned char extra;
 if(okay&&(read(fd,&extra,1)!=0||fstat(fd,&after)||after.st_dev!=st->st_dev||after.st_ino!=st->st_ino||
   after.st_size!=st->st_size||after.st_mode!=st->st_mode||after.st_uid!=st->st_uid||after.st_gid!=st->st_gid))okay=0;
 if(close(fd))okay=0;
 if(!okay){free(copy);return -1;}
 CC_SHA256_Final(digest,&hash);if(contents)*contents=copy;return 1;
}
static int metal_previous_digest(const unsigned char digest[32]){
 static const unsigned char previous[][32]={
  {0x1d,0xdf,0xac,0x16,0x2b,0x31,0x87,0x2b,0xee,0xa1,0x8a,0x0f,0x1d,0xc8,0x93,0x3e,0x6d,0x2d,0x18,0x03,0x62,0x3b,0x0f,0x46,0xfa,0xc6,0xcb,0xde,0x51,0x49,0x8f,0x56},
  {0x51,0x41,0xe8,0x68,0x12,0x14,0xaf,0xfb,0x66,0x87,0x4f,0x7a,0x32,0x02,0x36,0xe6,0xda,0xf3,0x8d,0x90,0x0b,0xd9,0x79,0xda,0x94,0x8f,0xff,0x82,0xcb,0xcc,0xb7,0x54},
  {0xdf,0xc5,0xde,0x9d,0x68,0x13,0xf1,0x59,0x22,0x6c,0x85,0x19,0x3f,0x2f,0x47,0x0d,0x07,0x4c,0xeb,0xbd,0x2a,0x5f,0x8e,0xa7,0x7e,0x53,0xa2,0xbe,0x11,0x17,0x61,0x0c}
 };
 for(unsigned i=0;i<sizeof previous/sizeof previous[0];++i)if(!memcmp(digest,previous[i],32))return 1;
 return 0;
}
static int metal_sync_parent(const char *path){
 char directory[512];if(strlen(path)>=sizeof directory)return -1;
 strcpy(directory,path);char *slash=strrchr(directory,'/');
 if(!slash)strcpy(directory,".");else if(slash==directory)slash[1]=0;else *slash=0;
 int fd=open(directory,O_RDONLY|O_NOFOLLOW);if(fd<0)return -1;
 struct stat st;int okay=!fstat(fd,&st)&&S_ISDIR(st.st_mode)&&st.st_uid==0&&st.st_gid==0&&!(st.st_mode&022);
 int result=okay?fsync(fd):-1;if(close(fd))result=-1;return result;
}
#endif
static int metal_directory(const char *path){
 if(mkdir(path,0755)&&errno!=EEXIST)return -1;
 struct stat st;
 return !lstat(path,&st)&&S_ISDIR(st.st_mode)&&st.st_uid==0&&(st.st_mode&07777)==0755?0:-1;
}
/* Only the exact bundle shipped before this build may be replaced; anything
 * else is left alone so an unknown installation is never overwritten. */
static int metal_upgrade(const char *path,const unsigned char *data,size_t bytes){
#if defined(__APPLE__)
 if(!data||!bytes||bytes>24*1024*1024)return -1;
 char backup[512],stage[512],restore[512];
 if(snprintf(backup,sizeof backup,"%s.pearl-backup-u13",path)>=(int)sizeof backup||
    snprintf(stage,sizeof stage,"%s.pearl-stage-u13",path)>=(int)sizeof stage||
    snprintf(restore,sizeof restore,"%s.pearl-restore-u13",path)>=(int)sizeof restore)return -1;
 unsigned char desired[32],target_digest[32],backup_digest[32],stage_digest[32],check_digest[32];
 CC_SHA256_CTX hash;CC_SHA256_Init(&hash);CC_SHA256_Update(&hash,data,(CC_LONG)bytes);CC_SHA256_Final(desired,&hash);
 unsigned char *old=NULL,*saved=NULL;struct stat target_st,backup_st,stage_st,check_st;
 int result=-1,target=metal_read_file(path,&old,&target_st,target_digest);
 int backup_present=metal_read_file(backup,&saved,&backup_st,backup_digest);
 int stage_present=metal_read_file(stage,NULL,&stage_st,stage_digest);
 if(target<0||backup_present<0||stage_present<0)goto done;
 if(backup_present&&!metal_previous_digest(backup_digest))goto done;
 if(stage_present&&((size_t)stage_st.st_size!=bytes||memcmp(stage_digest,desired,32)))goto done;
 if(target&&(size_t)target_st.st_size==bytes&&!memcmp(target_digest,desired,32)){result=0;goto done;}
 if(target&&!metal_previous_digest(target_digest))goto done;
 if(target&&backup_present&&(target_st.st_size!=backup_st.st_size||memcmp(target_digest,backup_digest,32)))goto done;
 if(target&&!backup_present){
  if(app_file(backup,old,(size_t)target_st.st_size,0755))goto done;
  backup_present=metal_read_file(backup,&saved,&backup_st,backup_digest);
  if(backup_present!=1||backup_st.st_size!=target_st.st_size||memcmp(backup_digest,target_digest,32))goto done;
 }
 if(app_file(stage,data,bytes,0755))goto done;
 if(metal_read_file(stage,NULL,&stage_st,stage_digest)!=1||(size_t)stage_st.st_size!=bytes||memcmp(stage_digest,desired,32))goto done;
 if(metal_sync_parent(path))goto done;
 if(target){
  if(metal_read_file(path,NULL,&check_st,check_digest)!=1||check_st.st_dev!=target_st.st_dev||
    check_st.st_ino!=target_st.st_ino||check_st.st_size!=target_st.st_size||memcmp(check_digest,target_digest,32))goto done;
 }else if(!lstat(path,&check_st)||errno!=ENOENT)goto done;
 /* The backup is a verified copy. Rename only the fresh stage over the
  * verified target, preserving historical backups and code vnode identity. */
 if(rename(stage,path))goto done;
 if(!metal_sync_parent(path)&&metal_read_file(path,NULL,&check_st,check_digest)==1&&check_st.st_ino==stage_st.st_ino&&
   check_st.st_dev==stage_st.st_dev&&(size_t)check_st.st_size==bytes&&!memcmp(check_digest,desired,32)){result=0;goto done;}
 /* A failed readback restores through another fresh vnode; the backup
  * remains in place even if rollback itself fails. Unknown files are kept. */
 if(lstat(path,&check_st)||check_st.st_ino!=stage_st.st_ino||check_st.st_dev!=stage_st.st_dev)goto done;
 if(saved){
  if(!app_file(restore,saved,(size_t)backup_st.st_size,0755)){
   if(metal_read_file(restore,NULL,&check_st,check_digest)==1&&check_st.st_size==backup_st.st_size&&
     !memcmp(check_digest,backup_digest,32)){
    if(!rename(restore,path))(void)metal_sync_parent(path);
   }
  }
 }else (void)unlink(path);
done:
 free(old);free(saved);return result;
#else
 return app_file(path,data,bytes,0755);
#endif
}
#endif
int pearl_install_metal(void){
#if PEARL_METAL_HAS_BUNDLE
 const char *directory="/System/Library/Extensions/NativeMaliMetal.bundle";
 const char *executable="/System/Library/Extensions/NativeMaliMetal.bundle/NativeMaliMetal";
 if(metal_directory(directory)||
    app_file("/System/Library/Extensions/NativeMaliMetal.bundle/Info.plist",pearl_metal_info,sizeof(pearl_metal_info),0644)||
    metal_upgrade(executable,pearl_metal_executable,sizeof(pearl_metal_executable))){
  say("Pearl Metal bundle installation failed;accelerator remains disabled");return -1;
 }
 say("Pearl Metal bundle installed;starting finite selftest,accelerator remains disabled");
 int console=open("/dev/console",O_WRONLY);
 if(console>=0){dup2(console,STDOUT_FILENO);dup2(console,STDERR_FILENO);close(console);}
 setenv("RUST_BACKTRACE","1",1);
 void *library=dlopen(executable,RTLD_NOW|RTLD_LOCAL);
 if(!library){say("Pearl Metal dlopen failed: %s",dlerror());return -1;}
 int (*test)(void)=(int (*)(void))dlsym(library,"pearl_metal_selftest");
 if(!test){say("Pearl Metal selftest symbol unavailable");return -1;}
 int result=test();say("Pearl Metal bridge selftest result=%d;system Metal publication unchanged",result);
 return result? -1:0;
#else
 return 0;
#endif
}
