#!/usr/bin/env python3
"""Replay the Safari CS_FATAL snapshot through production queue/state polling."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
SOURCE = ROOT / 'devices/mediatek/xiaomi-pearl/pearl_gpu/pearl.mali610.c'


def definition(source, signature):
    start = source.index(signature)
    at = source.index('{', start) + 1
    depth = 1
    while depth:
        depth += (source[at] == '{') - (source[at] == '}')
        at += 1
    return source[start:at]


HARNESS = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <errno.h>
#include <stdio.h>
typedef uintptr_t vm_offset_t;
#define MALI_UAPI_MAX_CSGS 8U
#define kCsFatalBit (1U<<30)
#define kCsFaultBit (1U<<31)
#define kCsTilerOomBit (1U<<26)
#define kCsfDoorbellBase 4U
#define kAsFaultStatus 8U
#define kIntRaw 12U
STRUCTS
struct csg_input {uint32_t cs_irq_ack,doorbell_req;};
struct csg_output {uint32_t cs_irq_req,doorbell_ack;};
struct glb_input {uint32_t doorbell_req;};
struct glb_output {uint32_t doorbell_ack;};
struct mali_uapi_queue {
 bool active,oom_handling;uint64_t completed_seq;
 struct cs_input *cs_in;struct cs_output *cs_out;struct cs_user_output *uout;
};
struct mali_uapi_group {
 bool active,hw_bound,timedout;uint32_t fatal_queues,queue_count,vm_id,csg_slot;
 struct mali_uapi_queue queues[3];struct {uintptr_t kva;} sync_mem;
 struct csg_input *csg_in;struct csg_output *csg_out;
 struct glb_input *glb_in;struct glb_output *glb_out;
};
struct mali_uvm {unsigned as_slot;bool unusable;};
static struct mali_uapi_group gUserGroups[MALI_UAPI_MAX_CSGS];
static struct mali_uvm vm;
static struct {int mem;} shared,*gShared=&shared;
static bool gMaliApiLockInit=true,held,live=true;
static int gMaliApiLock;
static uint32_t address_fault,gpu_fault;
static void lck_mtx_lock(int *lock){(void)lock;assert(!held);held=true;}
static void lck_mtx_unlock(int *lock){(void)lock;assert(held);held=false;}
static void FlushPoC_DcacheRegion(vm_offset_t base,size_t bytes){(void)base;(void)bytes;assert(held);}
static bool mali_uapi_hw_live_locked(void){assert(held);return live;}
static struct mali_uvm *mali_uvm_by_id_locked(uint32_t id){assert(held);assert(id==4);return &vm;}
static uint32_t asReg(unsigned slot,uint32_t offset){assert(slot==4&&offset==kAsFaultStatus);return 100;}
static uint32_t mrd(uint32_t offset){return offset==kIntRaw?gpu_fault:address_fault;}
static void mwr(uint32_t offset,uint32_t value){(void)offset;(void)value;}
static void mem_flush(int *memory){(void)memory;}
static bool pearl_mali610_tiler_oom_grow(uint32_t id,uint64_t heap,uint64_t *encoded,uint32_t *count){
 (void)id;(void)heap;(void)encoded;(void)count;assert(!"unexpected OOM in fatal fixture");return false;
}
PRODUCTION
static struct cs_input input;static struct cs_output output;
static struct cs_user_output user_output;
static struct csg_input csg_in;static struct csg_output csg_out;
static uint64_t fences[24];
static void reset(void){
 memset(gUserGroups,0,sizeof(gUserGroups));memset(&input,0,sizeof input);
 memset(&output,0,sizeof output);memset(&user_output,0,sizeof user_output);
 memset(fences,0,sizeof fences);memset(&csg_in,0,sizeof csg_in);memset(&csg_out,0,sizeof csg_out);
 struct mali_uapi_group *g=&gUserGroups[6];g->active=true;g->hw_bound=true;
 g->queue_count=3;g->vm_id=4;g->csg_slot=1;g->sync_mem.kva=(uintptr_t)fences;
 g->csg_in=&csg_in;g->csg_out=&csg_out;g->queues[2].active=true;
 g->queues[2].cs_in=&input;g->queues[2].cs_out=&output;g->queues[2].uout=&user_output;
 vm.as_slot=4;vm.unusable=false;address_fault=gpu_fault=0;live=true;assert(!held);
 input.req=0x501;output.ack=0;output.fault=0x7cf00000;output.fatal=0x0180001f;
 fences[16]=82998;
}
static void state(uint32_t expected){
 uint32_t flags=99,fatal=99;assert(pearl_mali610_group_get_state(7,&flags,&fatal)==0);
 assert(flags==(expected?2U:0U)&&fatal==expected&&!held);
}
static void poll(int expected,bool done){
 bool completed=!done;assert(pearl_mali610_queue_poll(7,2,83000,&completed)==expected);
 assert(!held);if(!expected)assert(completed==done);
}
int main(void){
 // Exact captured Safari failure: raw payload without a published fatal event.
 reset();state(0);poll(0,false);state(0);assert(!vm.unusable);
 fences[16]=83000;poll(0,true);state(0);
 // Real fatal publication is permanent even if its payload has not arrived.
 reset();output.ack|=kCsFatalBit;output.fatal=0;poll(EIO,false);state(4);
 input.req|=kCsFatalBit;state(4);
 // A toggle in the other direction is equally valid, including payload zero.
 reset();input.req|=kCsFatalBit;output.fatal=0;state(4);
 reset();input.req|=kCsFatalBit;output.ack|=kCsFatalBit;state(0);poll(0,false);
 // Retained payload never creates a new fatal for an unbound hardware slot.
 reset();gUserGroups[6].hw_bound=false;state(0);poll(0,false);
 // GPU/MMU errors and loss of hardware readiness retain their failure paths.
 reset();address_fault=0xd8;poll(EIO,false);assert(vm.unusable);state(4);
 reset();gpu_fault=1;poll(EIO,false);assert(!vm.unusable);state(4);
 reset();live=false;poll(ENXIO,false);state(0);
 puts("PASS: captured unannounced CS_FATAL, both published toggles, sticky failure, completion, MMU/GPU faults and hardware loss");
}
'''


class CsfFatalEventTests(unittest.TestCase):
    def test_captured_snapshot_and_genuine_fault_paths(self):
        source = SOURCE.read_text()
        structs = '\n'.join(definition(source, signature) + ';' for signature in (
            'struct cs_input {', 'struct cs_output {', 'struct cs_user_output {'))
        production = '\n'.join(definition(source, signature) for signature in (
            'static bool\nmali_cs_fatal_pending(', 'int\npearl_mali610_group_get_state(',
            'int\npearl_mali610_queue_poll('))
        production = production.replace('__asm__ volatile ("dsb sy" ::: "memory");', '')
        with tempfile.TemporaryDirectory(prefix='pearl-csf-fatal-') as directory:
            root = Path(directory)
            (root / 'fixture.c').write_text(HARNESS.replace('STRUCTS', structs).replace('PRODUCTION', production))
            subprocess.run([os.environ.get('HOST_CC', 'cc'), '-std=c11', '-O1', '-g',
                '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                str(root / 'fixture.c'), '-o', str(root / 'fixture')], check=True)
            subprocess.run([str(root / 'fixture')], check=True, timeout=15)


if __name__ == '__main__':
    unittest.main()
