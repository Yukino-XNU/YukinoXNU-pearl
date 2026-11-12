/* SPDX-License-Identifier: MIT */
/* Finite root registrar only; no accelerator publication here. */
#pragma once
#include <dlfcn.h>
#if PEARL_METAL_HAS_BUNDLE
static int metal_directory(const char *path){
 if(mkdir(path,0755)&&errno!=EEXIST)return -1;
 struct stat st;
 return !lstat(path,&st)&&S_ISDIR(st.st_mode)&&st.st_uid==0&&(st.st_mode&07777)==0755?0:-1;
}
#endif
int pearl_install_metal(void){
#if PEARL_METAL_HAS_BUNDLE
 const char *directory="/System/Library/Extensions/NativeMaliMetal.bundle";
 const char *executable="/System/Library/Extensions/NativeMaliMetal.bundle/NativeMaliMetal";
 if(metal_directory(directory)||
    app_file("/System/Library/Extensions/NativeMaliMetal.bundle/Info.plist",pearl_metal_info,sizeof(pearl_metal_info),0644)||
    app_file(executable,pearl_metal_executable,sizeof(pearl_metal_executable),0755)){
  say("Pearl Metal bundle installation failed;accelerator remains disabled");return -1;
 }
 say("Pearl Metal bundle installed;starting finite selftest,accelerator remains disabled");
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
