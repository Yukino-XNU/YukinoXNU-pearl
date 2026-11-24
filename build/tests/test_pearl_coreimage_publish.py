#!/usr/bin/env python3
"""A signed image update replaces inode identity while preserving exact backups."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from test_pearl_native import function

ROOT=Path(__file__).resolve().parents[2]
MODEL=r'''
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <string>
#include <vector>
#include <map>
#include <memory>
#include <fcntl.h>
using namespace std;
struct Node {vector<unsigned char> data;int type=1;unsigned uid=0,gid=0,mode=0755;bool stale_signature=false;};
typedef Node *vnode_t;typedef void *vfs_context_t;
struct pearl_gpu_asset {const char *path;const unsigned char *data;unsigned packed_bytes,raw_bytes,mode;};
struct vnode_attr {unsigned va_uid,va_gid,va_mode;};
struct componentname {int cn_nameiop,cn_flags,cn_namelen,cn_pnlen;char *cn_nameptr,*cn_pnbuf;};
#define VATTR_INIT(p) memset(p,0,sizeof(*p))
#define VATTR_WANTED(p,f) ((void)0)
#define FREAD 1
#define FWRITE 2
#define VNODE_LOOKUP_NOFOLLOW 1
#define Z_WAITOK 1
#define MNT_WAIT 1
#define VDIR 2
#define DELETE 1
#define RENAME 2
#define ISLASTCN 1
#define VNODE_UPDATE_NAME 1
#define VNODE_UPDATE_PARENT 2
#define __DECONST(t,p) const_cast<t>(p)
static const string dir="/System/Library/Extensions/NativeMaliMetal.bundle";
static const string target=dir+"/NativeMaliMetal",stage=target+".pearl-coreimage-v5-stage";
static const string backup=target+".pearl-coreimage-v5-original",marker=dir+"/.pearl-coreimage-v5-active";
static map<string,Node *> paths;static vector<unique_ptr<Node>> nodes;
static unsigned renames;static string fault;
static Node *make(string path,vector<unsigned char> data,unsigned mode=0755){
    nodes.push_back(make_unique<Node>());Node *n=nodes.back().get();n->data=data;n->mode=mode;paths[path]=n;return n;
}
static void *kalloc_data(size_t n,unsigned){return malloc(n);}
static void kfree_data(void *p,size_t){free(p);}
static vfs_context_t vfs_context_current(){return nullptr;}
static int decode_asset(const pearl_gpu_asset *a,unsigned char *p){memcpy(p,a->data,a->raw_bytes);return 0;}
static int vnode_lookup(const char *p,int,vnode_t *out,vfs_context_t){
    auto it=paths.find(p);if(it==paths.end()){*out=nullptr;return ENOENT;}*out=it->second;return 0;
}
static int vnode_open(const char *p,int,int,int,vnode_t *out,vfs_context_t c){return vnode_lookup(p,0,out,c);}
static int vnode_close(vnode_t,int,vfs_context_t){return 0;}
static void vnode_put(vnode_t){}
static int vnode_getattr(vnode_t n,vnode_attr *a,vfs_context_t){a->va_uid=n->uid;a->va_gid=n->gid;a->va_mode=n->mode;return 0;}
static int vnode_vtype(vnode_t n){return n->type;}
static void *vnode_mount(vnode_t){return (void *)1;}
static int check_asset_file(vnode_t n,const pearl_gpu_asset *a,const unsigned char *data){
    return n->type!=1||n->uid||n->gid||n->mode!=a->mode||n->data.size()!=a->raw_bytes||memcmp(n->data.data(),data,a->raw_bytes)?EEXIST:0;
}
static int install_file(const pearl_gpu_asset *a,const unsigned char *data){
    if(fault=="marker-write"&&a->path==marker)return EIO;
    if(paths.count(a->path))return check_asset_file(paths[a->path],a,data);
    make(a->path,vector<unsigned char>(data,data+a->raw_bytes),a->mode);return 0;
}
static int create_fresh_file(const pearl_gpu_asset *a,const unsigned char *data,vnode_t *out){
    if(paths.count(a->path))return EEXIST;
    *out=make(a->path,vector<unsigned char>(data,data+a->raw_bytes),a->mode);
    return fault=="stage-write"?EIO:0;
}
static int unlink_path(const char *p,vnode_t expected){
    if(!paths.count(p)||paths[p]!=expected)return EEXIST;
    paths.erase(p);return 0;
}
static int VNOP_FSYNC(vnode_t,int,vfs_context_t){return 0;}
static int VNOP_RENAME(vnode_t,vnode_t from,componentname *f,vnode_t,vnode_t to,componentname *t,vfs_context_t){
    if(fault=="rename")return EIO;
    string a=dir+"/"+f->cn_nameptr,b=dir+"/"+t->cn_nameptr;
    assert(paths[a]==from&&paths[b]==to&&from!=to&&!from->stale_signature);
    paths.erase(a);paths[b]=from;++renames;return 0;
}
static void vnode_update_identity(vnode_t,vnode_t,const char *,int,int,int){}
static void cache_purge_negatives(vnode_t){}
SHA
PUBLISH
int main(){
    unsigned char bytes[]={1,2,3,4,5,6,7,8};vector<unsigned char> wanted(bytes,bytes+8);
    unsigned char prior[]={8,7,6,5,4,3,2,1};vector<unsigned char> previous(prior,prior+8);
    const pearl_gpu_asset asset={"unused",bytes,8,8,0755};
    const pearl_gpu_asset original={target.c_str(),prior,8,8,0755};
    for(string scenario:{"success","unknown-target","marker-conflict","backup-conflict","stage-conflict","stage-write","rename","marker-write"}){
        paths.clear();nodes.clear();fault=scenario;renames=0;
        Node *parent=make(dir,{});parent->type=VDIR;
        Node *old=make(target,previous);old->stale_signature=true;
        if(scenario=="unknown-target")old->data[0]^=1;
        if(scenario=="marker-conflict")make(marker,{255},0600);
        if(scenario=="backup-conflict")make(backup,{255});
        if(scenario=="stage-conflict")make(stage,{255});
        int error=publish_coreimage_fresh(&original,&asset,target.c_str());
        if(scenario=="success"){
            assert(!error&&paths[target]!=old&&old->stale_signature&&!paths[target]->stale_signature);
            assert(paths[target]->data==wanted&&paths[backup]->data==previous&&paths[marker]->data.size()==32&&renames==1);
            Node *active=paths[target];assert(!publish_coreimage_fresh(&original,&asset,target.c_str())&&paths[target]==active&&renames==1);
        }else if(scenario=="marker-write"){
            assert(error&&renames==1&&paths[target]!=old&&paths[target]->data==wanted&&paths[backup]->data==previous);
            fault="success";assert(!publish_coreimage_fresh(&original,&asset,target.c_str())&&paths[marker]->data.size()==32);
        }else{
            assert(error&&!renames&&paths[target]==old&&old->stale_signature);
            if(scenario!="stage-conflict")assert(!paths.count(stage));
        }
    }
    return 0;
}
'''

class PublishTests(unittest.TestCase):
    def test_fresh_inode_commit_recovery_and_unknown_files(self):
        src=(ROOT/'application/gpu/pearl_gpu_install.c').read_text()
        sha=src[src.index('struct pearl_sha256 {'):src.index('static int pearl_sha256_file(')]
        code=MODEL.replace('SHA',sha).replace('PUBLISH',function(src,'static int publish_coreimage_fresh('))
        with tempfile.TemporaryDirectory() as tmp:
            p=Path(tmp);(p/'publish.cpp').write_text(code)
            subprocess.run([os.environ.get('HOST_CXX','c++'),'-std=c++17','-Wall','-Wextra','-Werror',
                '-fsanitize=address,undefined',str(p/'publish.cpp'),'-o',str(p/'publish')],check=True)
            subprocess.run([str(p/'publish')],check=True,timeout=10)

if __name__=='__main__':unittest.main()
