#import <Foundation/Foundation.h>
#import <objc/message.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <errno.h>
#include <notify.h>
#include "pearl-app-assets.h"
extern void say(const char *,...);
static int app_file(const char *path,const unsigned char *data,size_t bytes,mode_t mode){
 int fd=open(path,O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW,mode);
 if(fd<0&&errno==EEXIST){
  fd=open(path,O_RDONLY|O_NOFOLLOW);if(fd<0)return -1;struct stat st;
  int okay=fstat(fd,&st)==0&&S_ISREG(st.st_mode)&&st.st_uid==0&&(st.st_mode&07777)==mode&&(size_t)st.st_size==bytes;
  unsigned char check[4096];size_t pos=0;
  while(okay&&pos<bytes){size_t n=bytes-pos;if(n>sizeof(check))n=sizeof(check);ssize_t got=read(fd,check,n);if(got!=(ssize_t)n||memcmp(check,data+pos,n))okay=0;pos+=n;}
  close(fd);return okay?0:-1;
 }
 if(fd<0)return -1;
 size_t pos=0;int okay=1;
 while(pos<bytes){ssize_t n=write(fd,data+pos,bytes-pos);if(n<=0){okay=0;break;}pos+=(size_t)n;}
 if(fchmod(fd,mode)||fsync(fd))okay=0;
 if(close(fd))okay=0;
 if(!okay)unlink(path);
 return okay?0:-1;
}
#include "pearl-metal-install.h"
#if PEARL_APP_HAS_PREVIOUS
static int app_executable(const char *directory, const unsigned char *fresh,
                          size_t fresh_size, const unsigned char *previous,
                          size_t previous_size, unsigned previous_version)
{
 if(previous_version<1||previous_version>6)return -1;
 char target[1024],backup[1024],stage[1024];
 if(snprintf(target,sizeof(target),"%s/gpu-test",directory)>=(int)sizeof(target)||
    snprintf(backup,sizeof(backup),"%s/gpu-test.pearl-%s",directory,previous_version==6?"pool-v6-original":previous_version==5?"row-v5-original":previous_version==4?"large-v4-original":previous_version==3?"graphics-v3-original":previous_version==2?"sync-v2-original":"original")>=(int)sizeof(backup)||
    snprintf(stage,sizeof(stage),"%s/gpu-test.pearl-%s",directory,previous_version==6?"metal-stage":previous_version==5?"pool-stage":previous_version==4?"row-stage":previous_version==3?"large-stage":previous_version==2?"graphics-stage":"sync-stage")>=(int)sizeof(stage))return -1;
 if(!app_file(target,fresh,fresh_size,0755))return 0;
 struct stat st;
 if(lstat(target,&st)||!S_ISREG(st.st_mode)||!previous||!previous_size||
    app_file(target,previous,previous_size,0755))return -1;
 if(app_file(backup,previous,previous_size,0755)||
    app_file(stage,fresh,fresh_size,0755))return -1;
 if(app_file(target,previous,previous_size,0755)||rename(stage,target))return -1;
 int fd=open(directory,O_RDONLY|O_DIRECTORY|O_NOFOLLOW);
 if(fd<0)return -1;
 int error=fsync(fd);if(close(fd))error=-1;
 return error?-1:app_file(target,fresh,fresh_size,0755);
}
#endif
int pearl_install_app(void){@autoreleasepool{
 const char *path="/Applications/PearlGPUTest.app";
 if(mkdir(path,0755)&&errno!=EEXIST)return -1;
 struct stat st;if(lstat(path,&st)||!S_ISDIR(st.st_mode)||st.st_uid!=0||(st.st_mode&07777)!=0755)return -1;
#if PEARL_APP_HAS_PREVIOUS
 if(app_executable(path,pearl_app_executable,sizeof(pearl_app_executable),
                   pearl_app_previous_executable,sizeof(pearl_app_previous_executable),PEARL_APP_PREVIOUS_VERSION))return -1;
#else
 if(app_file("/Applications/PearlGPUTest.app/gpu-test",pearl_app_executable,sizeof(pearl_app_executable),0755))return -1;
#endif
 if(app_file("/Applications/PearlGPUTest.app/Info.plist",pearl_app_info,sizeof(pearl_app_info),0644))return -1;
 say("Pearl GPU app installed, awaiting LaunchServices registration");
 NSData *recordData=[NSData dataWithBytes:pearl_app_registration length:sizeof(pearl_app_registration)];
 NSError *parseError=nil;
 id record=[NSPropertyListSerialization propertyListWithData:recordData options:NSPropertyListImmutable format:NULL error:&parseError];
 if(![record isKindOfClass:NSDictionary.class]||![record[@"CFBundleIdentifier"]isEqual:@"org.pearl.GPUTest"]||![record[@"Path"]isEqual:@"/Applications/PearlGPUTest.app"]){say("Pearl GPU app registration record invalid");return -1;}
 for(unsigned attempt=0;attempt<12;++attempt){
  @try {
   Class cls=NSClassFromString(@"LSApplicationWorkspace");
   SEL workspace=NSSelectorFromString(@"defaultWorkspace"),dictSelector=NSSelectorFromString(@"registerApplicationDictionary:"),urlSelector=NSSelectorFromString(@"registerApplication:");
   id ws=cls&&[cls respondsToSelector:workspace]?((id(*)(id,SEL))objc_msgSend)(cls,workspace):nil;
   BOOL dictionaryAPI=ws&&[ws respondsToSelector:dictSelector];
   BOOL urlAPI=ws&&[ws respondsToSelector:urlSelector];BOOL registered=NO;
   if(dictionaryAPI)registered=((BOOL(*)(id,SEL,id))objc_msgSend)(ws,dictSelector,record);
   else if(urlAPI)registered=((BOOL(*)(id,SEL,id))objc_msgSend)(ws,urlSelector,[NSURL fileURLWithPath:@"/Applications/PearlGPUTest.app"]);
   Class proxyClass=NSClassFromString(@"LSApplicationProxy");SEL lookup=NSSelectorFromString(@"applicationProxyForIdentifier:"),bundleURL=NSSelectorFromString(@"bundleURL");
   id proxy=proxyClass&&[proxyClass respondsToSelector:lookup]?((id(*)(id,SEL,id))objc_msgSend)(proxyClass,lookup,@"org.pearl.GPUTest"):nil;
   NSURL *actual=proxy&&[proxy respondsToSelector:bundleURL]?((id(*)(id,SEL))objc_msgSend)(proxy,bundleURL):nil;
   BOOL verified=[actual.path.stringByStandardizingPath isEqual:@"/Applications/PearlGPUTest.app"];
   say("Pearl GPU app LS attempt=%u workspace=%d dictAPI=%d urlAPI=%d accepted=%d proxy=%d",attempt+1,ws!=nil,dictionaryAPI,urlAPI,registered,verified);
   if(registered&&verified){notify_post("com.apple.mobile.application_installed");say("Pearl GPU app LaunchServices registration verified");return 0;}
  } @catch(NSException *exception){say("Pearl GPU app LS exception=%s",exception.name.UTF8String);}
  sleep(5);
 }
 say("Pearl GPU app registration timed out; files retained");return -1;
}}
