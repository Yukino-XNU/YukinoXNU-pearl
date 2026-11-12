#!/usr/bin/env python3
"""Independently walk every prepared firmware PTE and check its ownership."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
HARNESS = r'''
#include <lk/pearl_csf.h>
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static uint64_t walk(const struct pearl_csf_plan *p,uint32_t va){
    uint64_t address=p->root;
    for(unsigned level=0;level<4;++level){
        assert(address>=p->pa&&address+4096<=p->pa+p->bytes);
        int known=0;
        for(unsigned i=0;i<p->tables;++i)if(address==p->pa+p->table_offsets[i])known=1;
        assert(known);
        const uint64_t *entries=(void *)(p->pool+address-p->pa);
        uint64_t entry=entries[((uint64_t)va>>(39-level*9))&511];
        if(!entry)return 0;
        assert((entry&3)==3);
        if(level==3)return entry;
        address=entry&0x000000fffffff000ULL;
    }abort();
}
static void check_guards(unsigned char *storage){
    for(unsigned i=0;i<16384;++i){
        assert(storage[i]==0xa5);
        assert(storage[16384+PEARL_CSF_POOL_BYTES+i]==0xa5);
    }
}
int main(int argc,char **argv){
    assert(argc==2);FILE *f=fopen(argv[1],"rb");assert(f);
    unsigned char *fw=malloc(258048),*copy=malloc(258048);
    unsigned char *storage=aligned_alloc(16384,PEARL_CSF_POOL_BYTES+32768);assert(fw&&copy&&storage);
    assert(fread(fw,1,258048,f)==258048);fclose(f);
    memset(storage,0xa5,PEARL_CSF_POOL_BYTES+32768);void *pool=storage+16384;
    struct pearl_csf_plan p;
    assert(pearl_csf_prepare(&p,fw,258048,pool,0x52000000,PEARL_CSF_POOL_BYTES));
    assert(p.pages==333&&p.tables==8&&p.traces==5&&p.regions==12&&p.used<=p.bytes);
    unsigned pages=0;
    for(unsigned i=0;i<p.regions;++i){
        const struct pearl_csf_region *r=&p.region[i];
        for(unsigned va=r->start;va<r->end;va+=4096){
            uint64_t pte=walk(&p,va);
            assert((pte&0x000000fffffff000ULL)==p.pa+r->offset+va-r->start);
            assert(pte&0x400);
            assert((pte&0xc0)==((r->flags&2)?0x40:0xc0));
            assert(!!(pte&(1ULL<<54))==!(r->flags&4));
            assert(!(pte&0x3c)); /* All leaf attributes use index0/Normal-NC. */
            ++pages;
        }
    }
    assert(pages==333);
    for(unsigned va=0x03000000;va<0x03040000;va+=4096)assert(!walk(&p,va));
    assert(!walk(&p,0xfffff000)&&!walk(&p,0x08000000));
    assert(!pearl_csf_address(&p,0xfffffff0,32,0));
    assert(!pearl_csf_address(&p,0x01000000,4,1));
    assert(!pearl_csf_address(&p,0,4,1));
    assert(pearl_csf_address(&p,0,4,0));
    /* Executable bytes remain exact; configuration changes are only trace
     * initialization. Firmware has no write mapping for code/config. */
    unsigned char *code=pearl_csf_address(&p,0x01000000,65536,0);assert(code);
    assert(!memcmp(code,fw+3732,67292-3732));
    for(unsigned n=67292-3732;n<65536;++n)assert(!code[n]);
    check_guards(storage);
    assert(pearl_csf_add_region(&p,0x04400000,16384,3));
    assert(pearl_csf_add_region(&p,0x04500000,0x100000,3));
    unsigned split=(p.used+16383)&~16383U;
    struct pearl_csf_plan q;
    assert(pearl_csf_private_init(&q,(unsigned char *)pool+split,p.pa+split,p.bytes-split));
    p.bytes=split;
    assert(pearl_csf_add_region(&q,0x10000000,16384,1));
    assert(pearl_csf_add_region(&q,0x10004000,16384,3));
    assert(p.pa+p.bytes<=q.pa && q.pages==8);
    for(unsigned off=0;off<16384;off+=4096){
        uint64_t ring=walk(&q,0x10000000+off),result=walk(&q,0x10004000+off);
        assert((ring&0xc0)==0xc0 && (result&0xc0)==0x40);
        assert((ring&0x000000fffffff000ULL)>=q.pa);
        assert((result&0x000000fffffff000ULL)>=q.pa);
    }
    assert(!walk(&p,0x10000000) && !walk(&q,0x04400000));
    assert(!pearl_csf_add_region(&q,0x10000000,4096,3));
    assert(!pearl_csf_add_region(&q,0xfffff000,8192,3));
    check_guards(storage);
    unsigned offsets[]={0,16,20,24,28,32,36,40,52,56,60,64,0x214,0x220};
    unsigned values[]={0,19,0,0x40,1,0,0x20,258049,0,0x40000000,1,0x80000000,0xfffffffc,0xffffffff};
    for(unsigned i=0;i<sizeof(offsets)/sizeof(offsets[0]);++i){
        memcpy(copy,fw,258048);memcpy(copy+offsets[i],&values[i],4);
        assert(!pearl_csf_prepare(&p,copy,258048,pool,0x52000000,PEARL_CSF_POOL_BYTES));
        check_guards(storage);
    }
    for(unsigned bytes=4096;bytes<=0x10000;bytes+=4096){
        memset(pool,0xcc,PEARL_CSF_POOL_BYTES);
        assert(!pearl_csf_prepare(&p,fw,258048,pool,0x52000000,bytes));
        for(unsigned i=bytes;i<PEARL_CSF_POOL_BYTES;++i)assert(((unsigned char *)pool)[i]==0xcc);
        check_guards(storage);
    }
    assert(!pearl_csf_prepare(&p,fw,258048,pool,0xffffc000,PEARL_CSF_POOL_BYTES));
    assert(!pearl_csf_prepare(&p,fw,258048,(char *)pool+4,0x52000000,PEARL_CSF_POOL_BYTES));
    assert(!pearl_csf_prepare(&p,fw,258048,pool,0x52000004,PEARL_CSF_POOL_BYTES));
    /* Deterministic malformed metadata corpus: acceptance may vary for
     * optional records, but it can never escape the caller's arena. */
    for(unsigned i=0;i<256;++i){
        memcpy(copy,fw,258048);unsigned at=20+(i*37)%748;
        copy[at]^=(unsigned char)(1U<<(i%8));
        (void)pearl_csf_prepare(&p,copy,258048,pool,0x52000000,PEARL_CSF_POOL_BYTES);
        check_guards(storage);
    }
    free(storage);free(copy);free(fw);
    puts("333 pages, permissions, protected holes, bounds and malformed metadata passed");
}
'''


class CsfMemoryTests(unittest.TestCase):
    def test_real_firmware_mapping_permissions_and_allocation_bounds(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            source = path / "memory.c"
            source.write_text(HARNESS)
            binary = path / "memory"
            subprocess.run([os.environ.get("HOST_CC", "cc"), "-std=c11", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", "-I" + str(ROOT / "application/include"),
                            str(source), str(ROOT / "application/gpu/pearl_csf.c"), "-o", str(binary)], check=True)
            subprocess.run([str(binary), str(ROOT / "out/pearl/firmware/mali_csffw.bin")], check=True, timeout=20)


if __name__ == "__main__":
    unittest.main()
