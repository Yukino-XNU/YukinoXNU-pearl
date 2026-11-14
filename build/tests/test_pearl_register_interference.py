#!/usr/bin/env python3
"""Compare the optimized graph builder against the original Mesa algorithm."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest
from test_pearl_native import function

ROOT = Path(__file__).resolve().parents[2]
MESA = ROOT / 'out/pearl/mesa-source'
SOURCE = Path('src/panfrost/compiler/bifrost/bi_ra.c')

HARNESS = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define MIN2(a,b) ((a)<(b)?(a):(b))
#define MAX2(a,b) ((a)>(b)?(a):(b))
#define ALIGN_POT(a,b) (((a)+(b)-1)&~((b)-1))
#define static_assert _Static_assert
#include "nodearray.h"
#define BITSET_WORD unsigned
#define BITSET_WORDS(n) (((n)+31)/32)
#define BITSET_SET(s,i) ((s)[(i)/32] |= 1u<<((i)%32))
#define BITSET_CLEAR(s,i) ((s)[(i)/32] &= ~(1u<<((i)%32)))
#define BITSET_FOREACH_SET(i,s,n) \
 for(unsigned word=0;word<BITSET_WORDS(n);++word) \
 for(unsigned bits=(s)[word],i; bits && ((i=word*32+__builtin_ctz(bits)),1);bits&=bits-1)
#define BITFIELD_MASK(n) ((n)==32?~0u:((1u<<(n))-1))
#define BITFIELD_BIT(n) (1u<<(n))
#define BITFIELD64_MASK(n) ((n)==64?~0ull:((1ull<<(n))-1))
#define BITFIELD64_BIT(n) (1ull<<(n))
#define EVEN_BITS_MASK (0x5555555555555555ull)
#define BI_OPCODE_MOV_I32 1
#define BI_OPCODE_BLEND 2
typedef struct {unsigned value,offset,type;} bi_index;
typedef struct {
 unsigned op,dest_count,src_count;
 bi_index dest[2],src[3];
 unsigned write[2],read[3];
 uint64_t preload_kill,preload_gen;
} bi_instr;
typedef struct {bi_instr *instructions;unsigned count;uint64_t reg_live_in;} bi_block;
#define bi_foreach_instr_in_block_rev(b,ins) \
 for(int k=(int)(b)->count-1;k>=0;--k) \
 for(bi_instr *ins=&(b)->instructions[k];ins;ins=NULL)
#define bi_foreach_dest(ins,d) for(unsigned d=0;d<(ins)->dest_count;++d)
#define bi_foreach_ssa_src(ins,s) \
 for(unsigned s=0;s<(ins)->src_count;++s) if((ins)->src[s].type==1)
static bool bi_is_ssa(bi_index a){return a.type==1;}
static unsigned bi_count_write_registers(bi_instr *i,unsigned d){return __builtin_popcount(i->write[d]);}
static unsigned bi_count_read_registers(bi_instr *i,unsigned s){return i->read[s];}
static unsigned bi_writemask(bi_instr *i,unsigned d){return i->write[d]<<i->dest[d].offset;}
static uint64_t bi_postra_liveness_ins(uint64_t live,bi_instr *i){return (live&~i->preload_kill)|i->preload_gen;}
struct lcra_state {unsigned node_count;uint64_t *affinity;nodearray *linear;bool trace;uint64_t interference_updates;};
ACTUAL_ADD
ACTUAL_UPDATE
ACTUAL_AFFINITY
ORIGINAL_MARK
OPTIMIZED_MARK
static uint32_t random_state=0xc0ff1234;
static uint32_t random32(void){random_state^=random_state<<13;random_state^=random_state>>17;return random_state^=random_state<<5;}
static struct lcra_state make(unsigned n){
 struct lcra_state l={.node_count=n,.affinity=calloc(n,sizeof(uint64_t)),.linear=calloc(n,sizeof(nodearray))};
 assert(l.affinity&&l.linear);for(unsigned i=0;i<n;++i)l.affinity[i]=UINT64_MAX;return l;
}
static unsigned constraint(nodearray *row,unsigned j){
 if(!nodearray_is_sparse(row))return row->dense[j];
 nodearray_sparse_foreach(row,e)if(nodearray_sparse_key(e)==j)return nodearray_sparse_value(e);
 return 0;
}
static void drop(struct lcra_state l){
 for(unsigned i=0;i<l.node_count;++i)nodearray_reset(&l.linear[i]);free(l.affinity);free(l.linear);
}
int main(void){
 for(unsigned trial=0;trial<300;++trial){
  unsigned n=3+random32()%80, count=1+random32()%150;
  bi_instr *ins=calloc(count,sizeof(*ins));uint8_t *old=calloc(n,1),*new=calloc(n,1);
  assert(ins&&old&&new);
  for(unsigned i=0;i<n;++i)old[i]=random32()%8==0?(1u<<(random32()%8)):0;
  memcpy(new,old,n);
  for(unsigned i=0;i<count;++i){
   bi_instr *v=&ins[i];v->op=random32()%6;v->dest_count=random32()%3;v->src_count=random32()%4;
   for(unsigned d=0;d<v->dest_count;++d){v->dest[d]=(bi_index){random32()%n,random32()%4,1};v->write[d]=BITFIELD_MASK(1+random32()%4);}
   for(unsigned s=0;s<v->src_count;++s){v->src[s]=(bi_index){random32()%n,random32()%4,random32()%2};v->read[s]=1+random32()%4;}
   v->preload_gen=BITFIELD64_BIT(random32()%64);v->preload_kill=BITFIELD64_BIT(random32()%64);
  }
  struct lcra_state a=make(n),b=make(n);bi_block ba={ins,count,0},bb=ba;
  uint64_t preload=(uint64_t)random32()<<32|random32();bool blend=trial&1,split=trial&2,align=trial&4;
  original_mark(&ba,&a,old,preload,n,blend,split,align);
  optimized_mark(&bb,&b,new,preload,n,blend,split,align);
  assert(ba.reg_live_in==bb.reg_live_in&&!memcmp(old,new,n));
  for(unsigned i=0;i<n;++i){
   assert(a.affinity[i]==b.affinity[i]);
   for(unsigned j=0;j<n;++j)assert(constraint(&a.linear[i],j)==constraint(&b.linear[i],j));
  }
  drop(a);drop(b);free(ins);free(old);free(new);
 }
 puts("PanVK RA: 300 mixed blocks preserve every component constraint, affinity, live mask and preload register");
}
'''


class InterferenceTests(unittest.TestCase):
    def test_graph_equivalence_against_original_mesa(self):
        with tempfile.TemporaryDirectory() as directory:
            p = Path(directory)
            original_path = p / SOURCE
            original_path.parent.mkdir(parents=True)
            source = (MESA / SOURCE).read_text()
            original_path.write_text(source)
            subprocess.run(['patch','--batch','--fuzz=0','--reverse','-p1','-i',
                            str(ROOT/'build/pearl-mesa/0001-live-register-interference.patch')],
                           cwd=p, check=True, stdout=subprocess.DEVNULL)
            original = original_path.read_text()
            code = HARNESS
            for token, signature in [('ACTUAL_ADD','static void\nlcra_add_node_interference('),
                                     ('ACTUAL_UPDATE','static void\nbi_liveness_ins_update_ra('),
                                     ('ACTUAL_AFFINITY','static uint64_t\nbi_make_affinity(')]:
                code = code.replace(token, function(source, signature))
            code = code.replace('ORIGINAL_MARK', function(original,'static void\nbi_mark_interference(').replace('bi_mark_interference(', 'original_mark('))
            code = code.replace('OPTIMIZED_MARK', function(source,'static void\nbi_mark_interference(').replace('bi_mark_interference(', 'optimized_mark('))
            harness = p/'interference.c';harness.write_text(code)
            binary = p/'interference'
            subprocess.run([os.environ.get('HOST_CC','cc'),'-std=c11','-O2','-g',
                            '-Wall','-Wextra','-Werror','-Wno-misleading-indentation',
                            '-fsanitize=address,undefined','-I'+str(MESA/SOURCE.parent),
                            str(harness),'-o',str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=40)


if __name__ == '__main__':
    unittest.main()
