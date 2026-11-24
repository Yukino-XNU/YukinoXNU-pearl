#!/usr/bin/env python3
"""Parse real iOS20H392 externs and reject malformed function containers."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT=Path(__file__).resolve().parents[2]
HARNESS=r'''
#include <cassert>
#include <cstdio>
#include <vector>
#include <cstring>
#include "FunctionList.h"
static unsigned externs;
static int visit(void *,const unsigned char *name,size_t n,unsigned type){assert(n&&n<256&&name[n]==0);if(type==5)++externs;return 0;}
int main(int argc,char **argv){
    assert(argc==3);FILE *f=fopen(argv[1],"rb");assert(f&&!fseek(f,0,SEEK_END));long size=ftell(f);rewind(f);
    std::vector<unsigned char> bytes(size);assert(fread(bytes.data(),1,size,f)==(size_t)size);fclose(f);
    assert(!pearl_metal_functions(bytes.data(),bytes.size(),visit,nullptr)&&externs==(unsigned)atoi(argv[2]));
    auto copy=bytes;copy[0]='x';assert(pearl_metal_functions(copy.data(),copy.size(),visit,nullptr)<0);
    copy=bytes;for(unsigned i=0;i<8;++i)copy[24+i]=255;assert(pearl_metal_functions(copy.data(),copy.size(),visit,nullptr)<0);
    copy=bytes;size_t at=pearl_metal_u64(copy.data()+24);for(unsigned i=0;i<4;++i)copy[at+i]=255;
    assert(pearl_metal_functions(copy.data(),copy.size(),visit,nullptr)<0);
    copy=bytes;at=pearl_metal_u64(copy.data()+24)+4;for(unsigned i=0;i<4;++i)copy[at+i]=255;
    assert(pearl_metal_functions(copy.data(),copy.size(),visit,nullptr)<0);
    assert(pearl_metal_functions(bytes.data(),88,visit,nullptr)<0);
    return 0;
}
'''

class FunctionListTests(unittest.TestCase):
    def test_real_extern_names_and_container_bounds(self):
        with tempfile.TemporaryDirectory() as tmp:
            p=Path(tmp);(p/'list.cpp').write_text('#include <cstdlib>\n'+HARNESS)
            subprocess.run([os.environ.get('HOST_CXX','c++'),'-std=c++17','-Wall','-Wextra','-Werror',
                '-fsanitize=address,undefined','-I'+str(ROOT/'build/pearl-metal'),str(p/'list.cpp'),'-o',str(p/'list')],check=True)
            root=ROOT/'out/pearl/hfs-originals/system/System/Library/Frameworks/CoreImage.framework'
            for name,count in [('ci_stdlib.metallib',192),('ci_filters.metallib',550),('ci_stdlib_stitchable.metallib',0)]:
                with self.subTest(library=name):subprocess.run([str(p/'list'),str(root/name),str(count)],check=True,timeout=10)

if __name__=='__main__':unittest.main()
