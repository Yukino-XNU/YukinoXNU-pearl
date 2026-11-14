/* SPDX-License-Identifier: MIT */
/* Finite root registrar only; no accelerator publication here. */
#pragma once
#include <dlfcn.h>
#include <stdlib.h>
#if PEARL_METAL_HAS_BUNDLE
#if defined(__APPLE__)
#include <CommonCrypto/CommonDigest.h>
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
 static const unsigned char previous[CC_SHA256_DIGEST_LENGTH] = { 0x1d, 0xdf, 0xac, 0x16, 0x2b, 0x31, 0x87, 0x2b, 0xee, 0xa1, 0x8a, 0x0f, 0x1d, 0xc8, 0x93, 0x3e, 0x6d, 0x2d, 0x18, 0x03, 0x62, 0x3b, 0x0f, 0x46, 0xfa, 0xc6, 0xcb, 0xde, 0x51, 0x49, 0x8f, 0x56 };
 int fd=open(path,O_RDONLY|O_NOFOLLOW);if(fd<0)return -1;struct stat st;
 int okay=fstat(fd,&st)==0&&S_ISREG(st.st_mode)&&st.st_uid==0&&(st.st_mode&07777)==0755;
 CC_SHA256_CTX hash;CC_SHA256_Init(&hash);unsigned char buffer[4096];ssize_t count=0;
 while(okay&&(count=read(fd,buffer,sizeof buffer))>0)CC_SHA256_Update(&hash,buffer,(CC_LONG)count);
 if(count<0)okay=0;close(fd);if(!okay)return -1;
 unsigned char digest[CC_SHA256_DIGEST_LENGTH];CC_SHA256_Final(digest,&hash);
 if(memcmp(digest,previous,sizeof digest))return -1;
 char backup[512],stage[512];
 if(snprintf(backup,sizeof backup,"%s.pearl-previous",path)>=(int)sizeof backup||
    snprintf(stage,sizeof stage,"%s.pearl-stage",path)>=(int)sizeof stage)return -1;
 unlink(stage);
 if(app_file(stage,data,bytes,0755))return -1;
 if(rename(path,backup)){unlink(stage);return -1;}
 if(rename(stage,path)){rename(backup,path);return -1;}
 return 0;
#else
 /* Host tests exercise the fresh-install path only. */
 (void)path;(void)data;(void)bytes;return -1;
#endif
}
#endif
int pearl_install_metal(void){
#if PEARL_METAL_HAS_BUNDLE
 const char *directory="/System/Library/Extensions/NativeMaliMetal.bundle";
 const char *executable="/System/Library/Extensions/NativeMaliMetal.bundle/NativeMaliMetal";
 if(metal_directory(directory)||
    app_file("/System/Library/Extensions/NativeMaliMetal.bundle/Info.plist",pearl_metal_info,sizeof(pearl_metal_info),0644)||
    (app_file(executable,pearl_metal_executable,sizeof(pearl_metal_executable),0755)&&
     metal_upgrade(executable,pearl_metal_executable,sizeof(pearl_metal_executable)))){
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
