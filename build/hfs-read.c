/* SPDX-License-Identifier: GPL-3.0-or-later
 * Bounded read-only inspection through the pinned libdmg-hfsplus API. */
#define _FILE_OFFSET_BITS 64
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <ctype.h>
#include <sys/wait.h>
#include <hfs/hfsplus.h>

char endianness;
struct mapping {
    const unsigned char *bytes; size_t size; int fd;
    const char *serial; uint64_t cache_offset, fetched;
    size_t cache_size; unsigned char cache[65536];
};
static void fail(const char *why) { fprintf(stderr,"hfs-read: %s\n",why);exit(1); }
static size_t adb_read(const char *serial,const char *mode,const char *command,void *out,size_t limit)
{
    int fds[2];if(pipe(fds))fail("pipe failed");
    pid_t pid=fork();if(pid<0)fail("fork failed");
    if(!pid){
        close(fds[0]);if(dup2(fds[1],STDOUT_FILENO)<0)_exit(126);close(fds[1]);
        execlp("adb","adb","-s",serial,mode,command,(char *)NULL);_exit(127);
    }
    close(fds[1]);size_t n=0;ssize_t got;unsigned char extra;
    while(n<limit && (got=read(fds[0],(unsigned char *)out+n,limit-n))>0)n+=(size_t)got;
    got=read(fds[0],&extra,1);close(fds[0]);int status;
    if(waitpid(pid,&status,0)!=pid || !WIFEXITED(status) || WEXITSTATUS(status) || got!=0)
        fail("ADB read failed or exceeded bound");
    return n;
}
static int read_image(io_func *io,off_t offset,size_t size,void *out)
{
    struct mapping *m=io->data;
    if(offset<0 || (uint64_t)offset>m->size || size>m->size-(uint64_t)offset)fail("read outside image");
    if(m->serial){
        unsigned char *p=out;
        while(size){
            uint64_t base=(uint64_t)offset&~UINT64_C(65535);
            if(!m->cache_size || m->cache_offset!=base){
                size_t count=m->size-base>65536?65536:(size_t)(m->size-base);
                if(m->fetched>128*1024*1024-count)fail("remote inspection exceeds 128 MiB");
                char command[192];snprintf(command,sizeof(command),
                    "dd if=/dev/block/by-name/iosroot bs=4096 skip=%"PRIu64" count=%zu 2>/dev/null",base/4096,(count+4095)/4096);
                if(adb_read(m->serial,"exec-out",command,m->cache,count)!=count)fail("short remote block read");
                m->cache_offset=base;m->cache_size=count;m->fetched+=count;
            }
            size_t skip=(size_t)((uint64_t)offset-base),n=m->cache_size-skip;if(n>size)n=size;
            memcpy(p,m->cache+skip,n);p+=n;offset+=(off_t)n;size-=n;
        }
        return TRUE;
    }
    memcpy(out,m->bytes+offset,size);return TRUE;
}
static int refuse_write(io_func *io __attribute__((unused)),off_t offset __attribute__((unused)),
                         size_t size __attribute__((unused)),void *data __attribute__((unused)))
{fail("library attempted a write through the read-only inspector");return FALSE;}
static void close_image(io_func *io)
{
    struct mapping *m=io->data;
    if(m->serial)return;
    if(munmap((void *)m->bytes,m->size) || close(m->fd))fail("close failed");
}
int main(int argc,char **argv)
{
    if(argc<3 || argc>4)fail("usage: hfs-read IMAGE|adb:SERIAL PATH [--stat|--list|HEAD_BYTES]");
    struct mapping m={.fd=-1};struct stat st;
    if(!strncmp(argv[1],"adb:",4)){
        m.serial=argv[1]+4;if(!*m.serial)fail("missing ADB serial");
        for(const unsigned char *p=(const unsigned char *)m.serial;*p;++p)
            if(!isalnum(*p)&&*p!='_'&&*p!='-')fail("invalid ADB serial");
        char text[64]={0};size_t n=adb_read(m.serial,"shell","blockdev --getsize64 /dev/block/by-name/iosroot",text,sizeof(text)-1);
        if(!n)fail("missing remote capacity");
        char *end=NULL;unsigned long long size=strtoull(text,&end,10);
        while(end&&isspace((unsigned char)*end))++end;
        if(!end || *end || size<4096 || size>SIZE_MAX || size%4096)fail("invalid remote capacity");
        m.size=(size_t)size;
    }else{
        m.fd=open(argv[1],O_RDONLY|O_NOFOLLOW);
        if(m.fd<0 || fstat(m.fd,&st) || !S_ISREG(st.st_mode) || st.st_size<4096 ||
           (uint64_t)st.st_size>SIZE_MAX)fail("invalid image");
        m.size=(size_t)st.st_size;m.bytes=mmap(NULL,m.size,PROT_READ,MAP_PRIVATE,m.fd,0);
        if(m.bytes==MAP_FAILED)fail("cannot map image");
    }
    const uint16_t endian_probe=1;
    endianness=*(const unsigned char *)&endian_probe ? IS_LITTLE_ENDIAN:IS_BIG_ENDIAN;
    io_func io={.data=&m,.read=read_image,.write=refuse_write,.close=close_image};
    Volume *volume=openVolume(&io);if(!volume)fail("cannot open HFS volume");
    HFSPlusCatalogRecord *record=getRecordFromPath3(argv[2],volume,NULL,NULL,TRUE,FALSE,kHFSRootFolderID);
    if(!record)fail("required image path missing");
    HFSPlusBSDInfo *info=NULL;uint64_t length=0;
    if(record->recordType==kHFSPlusFileRecord){
        HFSPlusCatalogFile *file=(void *)record;info=&file->permissions;length=file->dataFork.logicalSize;
    }else if(record->recordType==kHFSPlusFolderRecord)info=&((HFSPlusCatalogFolder *)record)->permissions;
    else fail("unsupported catalog entry");
    if(argc==4 && !strcmp(argv[3],"--list")){
        if(record->recordType!=kHFSPlusFolderRecord)fail("directory required");
        CatalogRecordList *list=getFolderContents(((HFSPlusCatalogFolder *)record)->folderID,volume);
        unsigned count=0;puts("[");
        while(list){
            CatalogRecordList *next=list->next;
            if(count>=65536 || list->name.length>255)fail("directory exceeds inspection limit");
            if(list->record->recordType==kHFSPlusFileRecord || list->record->recordType==kHFSPlusFolderRecord){
                if(count++)puts(",");
                printf("{\"name\":\"");
                for(unsigned i=0;i<list->name.length;++i)printf("\\u%04x",list->name.unicode[i]);
                printf("\",\"directory\":%s}",list->record->recordType==kHFSPlusFolderRecord ? "true":"false");
            }
            free(list->record);free(list);list=next;
        }
        puts("\n]");
    }else if(argc==4 && !strcmp(argv[3],"--stat")){
        printf("{\"mode\":%u,\"uid\":%u,\"gid\":%u,\"size\":%"PRIu64"}\n",
               info->fileMode,info->ownerID,info->groupID,length);
    }else{
        if(record->recordType!=kHFSPlusFileRecord)fail("regular file required");
        uint64_t count=length;
        if(argc==4){char *end;unsigned long long head=strtoull(argv[3],&end,10);if(*end || !head)fail("invalid head size");if(head<count)count=head;}
        if(count>64*1024*1024)fail("read exceeds 64 MiB; request a bounded header");
        HFSPlusCatalogFile *file=(void *)record;
        io_func *data=openRawFile(file->fileID,&file->dataFork,record,volume);if(!data)fail("cannot open data fork");
        unsigned char buffer[65536];uint64_t at=0;
        while(at<count){size_t n=count-at>sizeof(buffer) ? sizeof(buffer):(size_t)(count-at);
            if(!READ(data,(off_t)at,n,buffer) || fwrite(buffer,1,n,stdout)!=n)fail("file read failed");
            at+=n;
        }
        CLOSE(data);
    }
    free(record);closeVolume(volume);close_image(&io);return 0;
}
