#!/usr/bin/env python3
"""Cross-build the frozen Pearl PanVK + matching Mali IOUserClient shim.

Inputs stay in out/pearl; this does not install files on the phone.
Host Mesa tools must be built first from the same source snapshot.
"""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess

ROOT=Path(__file__).resolve().parents[1]


def main():
    ap=argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--sdk',type=Path,required=True)
    ap.add_argument('--compiler',type=Path,default=Path('/usr/bin/clang-23'))
    ap.add_argument('--jobs',type=int,default=8)
    ap.add_argument('--python-path',action='append',default=[])
    args=ap.parse_args()
    work=ROOT/'out/pearl';src=work/'mesa-source';host=work/'mesa-host-local';frozen=work/'malimetal-source';shim=frozen/'darwin-drm';out=work/'mesa-ios';shimout=work/'darwin-drm';shimout.mkdir(exist_ok=True);(shimout/'pkgconfig').mkdir(exist_ok=True)
    sdk=args.sdk.resolve();cc=args.compiler.resolve();bindir=cc.parent
    assert (sdk/'SDKSettings.json').is_file() and (src/'meson.build').is_file()
    for tool in ['src/panfrost/clc/panfrost_compile','src/compiler/clc/mesa_clc','src/compiler/spirv/vtn_bindgen2']:
        assert (host/tool).is_file(),tool
    env=os.environ.copy()
    for key in ['LLVM_CONFIG','CLANG_BIN','CLANGDWARF_BIN','CLANGPDB_BIN','CC','CXX','CCC_OVERRIDE_OPTIONS','PKG_CONFIG_PATH','PKG_CONFIG_LIBDIR']:
        env.pop(key,None)
    env['PATH']=os.pathsep.join(str(host/t) for t in ['src/panfrost/clc','src/compiler/clc','src/compiler/spirv'])+os.pathsep+env.get('PATH','')
    env['PYTHONPATH']=os.pathsep.join(args.python_path)
    env['CCACHE_DIR']=str(work/'ccache')
    def run(command):
        print('RUN',*map(str,command),flush=True);subprocess.run(list(map(str,command)),cwd=ROOT,env=env,check=True)
    abi=ROOT/'application/include/lk'
    target=['-target','arm64-apple-ios16.0','-isysroot',str(sdk)]
    run([cc,*target,'-O2','-Wall','-Wextra','-fPIC','-I'+str(shim/'include'),'-I'+str(src/'include'),'-I'+str(abi),'-c',shim/'drm_darwin.c','-o',shimout/'drm_darwin.o'])
    run([bindir/'llvm-ar','rcs',shimout/'libdrm_darwin.a',shimout/'drm_darwin.o'])
    pc=(shim/'pkgconfig/libdrm.pc.in').read_text().replace('@PREFIX@',str(shim)).replace('@LIBDIR@',str(shimout));(shimout/'pkgconfig/libdrm.pc').write_text(pc)
    flags=target+['-I'+str(shim/'include'),'-UHAVE___BUILTIN_ADD_OVERFLOW_P','-UHAVE___BUILTIN_SUB_OVERFLOW_P']
    link=flags+['-fuse-ld=lld','-B'+str(bindir),'-Wl,-adhoc_codesign','-Wl,-S','-Wl,-x']
    def literal(value):return "'"+str(value).replace('\\','\\\\').replace("'","\\'")+"'"
    def array(values):return '['+', '.join(map(literal,values))+']'
    cross=work/'mesa-ios.cross'
    cross.write_text('[binaries]\nc = '+array([cc])+'\ncpp = '+array([cc,'--driver-mode=g++'])+'\nobjc = '+array([cc])+'\nar = '+literal(bindir/'llvm-ar')+'\nstrip = '+literal(bindir/'llvm-strip')+'\npkg-config = '+literal(shutil.which('pkg-config'))+'\n[host_machine]\nsystem = \'darwin\'\nsubsystem = \'ios\'\ncpu_family = \'aarch64\'\ncpu = \'arm64\'\nendian = \'little\'\n[properties]\nneeds_exe_wrapper = true\npkg_config_libdir = '+array([shimout/'pkgconfig'])+'\n[built-in options]\nc_args = '+array(flags)+'\ncpp_args = '+array(flags+['-stdlib=libc++'])+'\nobjc_args = '+array(flags)+'\nc_link_args = '+array(link)+'\ncpp_link_args = '+array(link+['-stdlib=libc++'])+'\nobjc_link_args = '+array(link)+'\n')
    if not (out/'build.ninja').exists():
        options=['-Dvulkan-drivers=panfrost','-Dgallium-drivers=','-Dplatforms=','-Dllvm=disabled','-Dmesa-clc=system','-Dprecomp-compiler=system','-Dglx=disabled','-Degl=disabled','-Dgbm=disabled','-Dopengl=false','-Dgles1=disabled','-Dgles2=disabled','-Dshared-glapi=disabled','-Dtools=','-Dvideo-codecs=','-Dvulkan-layers=','-Dxmlconfig=disabled','-Dshader-cache=disabled','-Dvalgrind=disabled','-Dlibunwind=disabled','-Dlmsensors=disabled','-Dzstd=disabled','-Dexpat=disabled','-Dbuild-tests=false','-Dbuildtype=release','-Db_ndebug=true']
        run(['meson','setup',out,src,'--cross-file',cross,'--wrap-mode=nodownload',*options])
    # Avoid dynamic_lookup during feature detection: it makes missing APIs look present.
    env['CCC_OVERRIDE_OPTIONS']='# +-Wl,-undefined,dynamic_lookup'
    run(['ninja','-C',out,'-j'+str(args.jobs),'src/panfrost/vulkan/libvulkan_panfrost.dylib'])
    run(['python3',frozen/'mesa-build/fix-weak-imports.py',out/'src/panfrost/vulkan/libvulkan_panfrost.dylib'])
    print('PanVK iOS library built; device execution and Metal integration pending.',flush=True)


if __name__=='__main__':main()
