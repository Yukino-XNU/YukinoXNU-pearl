#!/usr/bin/env python3
"""Run PanVK's actual cache/reset/reuse functions with authored BOs.

Requires the prepared Mesa tree; applies the tracked local patch in scratch.
The baseline must fail both byte-budget and concurrent-count regressions.
"""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
MESA = ROOT / 'out/pearl/mesa-source'
SOURCE = Path('src/panfrost/vulkan/panvk_mempool.c')
PATCH = ROOT / 'build/pearl-mesa/0004-bound-free-bo-cache-bytes.patch'


def function(source, signature):
    begin = source.index(signature)
    end = source.index('{', begin) + 1
    depth = 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[begin:end]


HARNESS = r'''
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "util/list.h"
#include "util/u_atomic.h"
#define MAX2(a,b) ((a)>(b)?(a):(b))
#define ALIGN_POT(a,b) (((a)+(b)-1)&~((b)-1))
#define VK_ERROR_OUT_OF_HOST_MEMORY (-1)
#define VK_SYSTEM_ALLOCATION_SCOPE_DEVICE 0
typedef int VkResult;
struct pan_kmod_bo { uint64_t size; };
struct panvk_priv_bo { struct list_head node; struct pan_kmod_bo *bo; };
struct panvk_bo_pool { struct list_head free_bos; };
struct panvk_device { int unused; };
struct panvk_pool {
    struct { size_t slab_size; } base;
    struct panvk_device *dev;
    struct { unsigned create_flags; bool owns_bos; } props;
    struct panvk_bo_pool *bo_pool,*big_bo_pool;
    struct list_head bos,big_bos;
    unsigned bo_count;
    struct panvk_priv_bo *transient_bo;
    unsigned transient_offset;
};
static unsigned made,freed;
static bool fail_alloc;
static struct panvk_device dev;
static uint64_t pan_kmod_bo_size(const struct pan_kmod_bo *bo) { return bo->size; }
static size_t panvk_get_gpu_page_size(struct panvk_device *d) { (void)d; return 4096; }
static struct panvk_priv_bo *bo_new(uint64_t bytes) {
    struct panvk_priv_bo *bo=calloc(1,sizeof *bo);
    assert(bo);bo->bo=malloc(sizeof *bo->bo);assert(bo->bo);bo->bo->size=bytes;
    __atomic_add_fetch(&made,1,__ATOMIC_RELAXED);return bo;
}
static void panvk_priv_bo_unref(struct panvk_priv_bo *bo) {
    if(!bo)return;
    __atomic_add_fetch(&freed,1,__ATOMIC_RELAXED);free(bo->bo);free(bo);
}
static VkResult panvk_priv_bo_create(struct panvk_device *d,uint64_t bytes,unsigned flags,
                                   int scope,struct panvk_priv_bo **out) {
    (void)d;(void)flags;(void)scope;
    if(fail_alloc){*out=NULL;return VK_ERROR_OUT_OF_HOST_MEMORY;}
    *out=bo_new(bytes);return 0;
}
GLOBALS
/* Force all producers to read the same pre-limit count once. The only
 * substitution is scheduling around an atomic read, not its value. */
static pthread_barrier_t producers;
static bool force_read_race;
static bool force_byte_race;
static _Thread_local bool raced;
static int32_t cache_read(int32_t *value) {
    int32_t answer=__atomic_load_n(value,__ATOMIC_ACQUIRE);
    bool match=value==&panvk_bo_pool_free_count && !force_byte_race;
#if HAS_BYTE_BUDGET
    match|=value==&panvk_bo_pool_free_bytes && force_byte_race;
#endif
    if(match && force_read_race && !raced) {
        raced=true;int r=pthread_barrier_wait(&producers);
        assert(r==0 || r==PTHREAD_BARRIER_SERIAL_THREAD);
    }
    return answer;
}
#undef p_atomic_read
#define p_atomic_read(value) cache_read(value)
HELPERS
CLEANUP
RETURN
ALLOCATE
RESET
static void cache_init(struct panvk_bo_pool *p) { list_inithead(&p->free_bos); }
static void pool_init(struct panvk_pool *p,struct panvk_bo_pool *small,struct panvk_bo_pool *big) {
    memset(p,0,sizeof *p);p->base.slab_size=65536;p->dev=&dev;p->props.owns_bos=true;
    p->bo_pool=small;p->big_bo_pool=big;list_inithead(&p->bos);list_inithead(&p->big_bos);
}
static void return_one(struct panvk_bo_pool *p,uint64_t bytes) {
    struct list_head list;list_inithead(&list);
    struct panvk_priv_bo *bo=bo_new(bytes);list_addtail(&bo->node,&list);
    panvk_bo_pool_return(p,&list);assert(list_is_empty(&list));
}
static unsigned cached_count(struct panvk_bo_pool *p) {
    unsigned n=0;list_for_each_entry(struct panvk_priv_bo,bo,&p->free_bos,node){(void)bo;n++;}return n;
}
static uint64_t cached_bytes(struct panvk_bo_pool *p) {
    uint64_t n=0;list_for_each_entry(struct panvk_priv_bo,bo,&p->free_bos,node)n+=bo->bo->size;return n;
}
static void finished(void) {
    assert(!panvk_bo_pool_free_count);assert(made==freed);
}
static void byte_budget(void) {
    struct panvk_bo_pool a,b;cache_init(&a);cache_init(&b);
    for(unsigned i=0;i<8;i++)return_one(&a,8u<<20);
    assert(cached_bytes(&a)==64u<<20);
    for(unsigned i=0;i<3;i++)return_one(&b,8u<<20);
    assert(cached_bytes(&a)+cached_bytes(&b)<=64u<<20);
    assert(cached_count(&b)==0 && panvk_bo_pool_free_count==8);
    panvk_bo_pool_cleanup(&a);panvk_bo_pool_cleanup(&b);finished();
    /* Oversized objects and failed byte reservations return no credits. */
    for(unsigned i=0;i<8;i++)return_one(&a,65u<<20);
    assert(!cached_count(&a));finished();
    return_one(&a,64u<<20);assert(cached_count(&a)==1);
    panvk_bo_pool_cleanup(&a);finished();
}
struct worker { struct panvk_bo_pool pool; uint64_t bytes; };
static void *race_return(void *arg) {
    struct worker *worker=arg;return_one(&worker->pool,worker->bytes);return NULL;
}
static void count_race(void) {
    enum {THREADS=32};struct worker workers[THREADS];pthread_t ids[THREADS];
    struct panvk_bo_pool full;cache_init(&full);
    for(unsigned i=0;i<1023;i++)return_one(&full,4096);
    assert(panvk_bo_pool_free_count==1023);
    assert(!pthread_barrier_init(&producers,NULL,THREADS));force_read_race=true;
    for(unsigned i=0;i<THREADS;i++){cache_init(&workers[i].pool);workers[i].bytes=4096;assert(!pthread_create(&ids[i],NULL,race_return,&workers[i]));}
    for(unsigned i=0;i<THREADS;i++)assert(!pthread_join(ids[i],NULL));
    force_read_race=false;assert(!pthread_barrier_destroy(&producers));
    unsigned count=cached_count(&full);
    for(unsigned i=0;i<THREADS;i++)count+=cached_count(&workers[i].pool);
    assert(count<=1024 && panvk_bo_pool_free_count==(int32_t)count);
    panvk_bo_pool_cleanup(&full);
    for(unsigned i=0;i<THREADS;i++)panvk_bo_pool_cleanup(&workers[i].pool);
    finished();
}
static void byte_race(void) {
#if HAS_BYTE_BUDGET
    enum {THREADS=16};struct worker workers[THREADS];pthread_t ids[THREADS];
    struct panvk_bo_pool full;cache_init(&full);return_one(&full,62u<<20);
    assert(!pthread_barrier_init(&producers,NULL,THREADS));
    force_read_race=true;force_byte_race=true;
    for(unsigned i=0;i<THREADS;i++){
        cache_init(&workers[i].pool);workers[i].bytes=2u<<20;
        assert(!pthread_create(&ids[i],NULL,race_return,&workers[i]));
    }
    for(unsigned i=0;i<THREADS;i++)assert(!pthread_join(ids[i],NULL));
    force_read_race=false;force_byte_race=false;assert(!pthread_barrier_destroy(&producers));
    uint64_t bytes=cached_bytes(&full);unsigned count=cached_count(&full);
    for(unsigned i=0;i<THREADS;i++){bytes+=cached_bytes(&workers[i].pool);count+=cached_count(&workers[i].pool);}
    assert(bytes==(64u<<20) && count==2 && panvk_bo_pool_free_count==2);
    panvk_bo_pool_cleanup(&full);
    for(unsigned i=0;i<THREADS;i++)panvk_bo_pool_cleanup(&workers[i].pool);
    finished();assert(!panvk_bo_pool_free_bytes);
#endif
}
static void reuse_accounting(void) {
    for(unsigned big=0;big<2;big++) {
        struct panvk_bo_pool small,large;struct panvk_pool p;
        cache_init(&small);cache_init(&large);pool_init(&p,&small,&large);
        struct panvk_bo_pool *cache=big?&large:&small;
        const uint64_t bytes=big?8u<<20:65536;return_one(cache,bytes);
        unsigned before=made;
        struct panvk_priv_bo *bo=panvk_pool_alloc_backing(&p,big?1u<<20:65536);
        assert(bo && bo->bo->size==bytes && made==before);
        assert(!panvk_bo_pool_free_count && !cached_count(cache));
        /* An 8 MiB allocation taken for a 1 MiB request returns 8 MiB of
         * credit, not merely the requested size. */
        return_one(cache,64u<<20);assert(cached_bytes(cache)==64u<<20);
        panvk_pool_reset(&p);assert(!p.transient_bo && !p.bo_count);
        assert(cached_bytes(cache)==64u<<20 && panvk_bo_pool_free_count==1);
        panvk_bo_pool_cleanup(&small);panvk_bo_pool_cleanup(&large);finished();
        fail_alloc=true;errno=0;
        assert(!panvk_pool_alloc_backing(&p,65536) && errno==-ENOMEM);
        fail_alloc=false;finished();
    }
}
static void reset_pools(void) {
    struct panvk_bo_pool small,big;struct panvk_pool p;
    cache_init(&small);cache_init(&big);pool_init(&p,&small,&big);
    assert(panvk_pool_alloc_backing(&p,4096));
    assert(panvk_pool_alloc_backing(&p,2u<<20));
    assert(p.bo_count==2);panvk_pool_reset(&p);
    assert(cached_count(&small)==1 && cached_count(&big)==1);
    assert(cached_bytes(&small)+cached_bytes(&big)==65536+(2u<<20));
    panvk_bo_pool_cleanup(&small);panvk_bo_pool_cleanup(&big);finished();
}
int main(int argc,char **argv) {
    assert(argc==2);
    if(!strcmp(argv[1],"bytes"))byte_budget();
    else if(!strcmp(argv[1],"race"))count_race();
    else if(!strcmp(argv[1],"byte-race"))byte_race();
    else if(!strcmp(argv[1],"reuse"))reuse_accounting();
    else if(!strcmp(argv[1],"reset"))reset_pools();
    else abort();
    puts("PanVK actual BO cache byte/count budget, release and reuse PASS");
}
'''


def harness(source):
    begin = source.index('#define PANVK_BO_POOL_MAX_FREE ')
    end = source.index('\nvoid\npanvk_bo_pool_cleanup', begin)
    prefix = source[begin:end]
    helper_at = prefix.find('\nstatic bool\n')
    globals_ = '#define HAS_BYTE_BUDGET ' + ('1' if helper_at >= 0 else '0') + '\n'
    globals_ += prefix if helper_at < 0 else prefix[:helper_at]
    helpers = '' if helper_at < 0 else prefix[helper_at:]
    replacements = {
        'GLOBALS': globals_, 'HELPERS': helpers,
        'CLEANUP': function(source, 'void\npanvk_bo_pool_cleanup('),
        'RETURN': function(source, 'static void\npanvk_bo_pool_return('),
        'ALLOCATE': function(source, 'static struct panvk_priv_bo *\npanvk_pool_alloc_backing('),
        'RESET': function(source, 'void\npanvk_pool_reset('),
    }
    out = HARNESS
    for name, value in replacements.items():
        out = out.replace(name, value)
    return out


class BoPoolTests(unittest.TestCase):
    def test_actual_patched_cache_and_baseline_regressions(self):
        if not (MESA / SOURCE).is_file():
            self.skipTest('prepared Mesa source is required for actual-function qualification')
        with tempfile.TemporaryDirectory(prefix='pearl-bo-pool-') as directory:
            p = Path(directory)
            target = p / SOURCE
            target.parent.mkdir(parents=True)
            target.write_bytes((MESA / SOURCE).read_bytes())
            forward = ['patch', '--batch', '--fuzz=0', '-p1', '-i', str(PATCH), '--forward']
            dry = subprocess.run(forward + ['--dry-run'], cwd=p, capture_output=True)
            if dry.returncode:
                reverse = subprocess.run(forward[:-1] + ['--reverse'], cwd=p, capture_output=True)
                self.assertEqual(reverse.returncode, 0, reverse.stdout + reverse.stderr)
            baseline = target.read_text()
            result = subprocess.run(forward, cwd=p, capture_output=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            patched = target.read_text()
            for name, source in [('baseline', baseline), ('patched', patched)]:
                (p / (name + '.c')).write_text(harness(source))
                command = [os.environ.get('HOST_CC', 'cc'), '-std=gnu11', '-O2', '-g',
                           '-Wall', '-Wextra', '-Werror', '-pthread',
                           '-I' + str(MESA / 'src'), '-I' + str(MESA / 'include'),
                           str(p / (name + '.c')), '-o', str(p / name)]
                if name == 'patched':
                    command[1:1] = ['-fsanitize=address,undefined']
                subprocess.run(command, check=True)
            for case in ['bytes', 'race']:
                result = subprocess.run([str(p / 'baseline'), case], capture_output=True, timeout=10)
                self.assertNotEqual(result.returncode, 0, 'baseline must expose ' + case + ' defect')
            for case in ['bytes', 'race', 'byte-race', 'reuse', 'reset']:
                result = subprocess.run([str(p / 'patched'), case], capture_output=True, text=True, timeout=10)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertIn('PASS', result.stdout)
        print('PASS: baseline fails byte and concurrent count bounds; patched actual cache/reset/reuse passes')


if __name__ == '__main__':
    unittest.main()
