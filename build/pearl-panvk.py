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
import hashlib
import tempfile
import re

ROOT=Path(__file__).resolve().parents[1]


def prepare_drm_source(source, destination):
    """Stage Pearl names without editing the hash-pinned upstream snapshot."""
    text = source.read_text()
    for old, new in [('HAKIOS_SERVICE', 'PEARL_GPU_SERVICE'),
                     ('HakiosGPU', 'PearlGPU'),
                     ('hakios.mali610.cpp', 'pearl.mali610.cpp'),
                     ('kHakiosMmapBaseOffset', 'KMMAP_BASE_OFFSET'),
                     ('hakios:render', 'pearl:render'),
                     ('darwin-drm(xaga)', 'darwin-drm(pearl)'),
                     ('xaga edition', 'Pearl edition'),
                     ('Pearl xaga Panthor', 'Pearl Panthor')]:
        text = text.replace(old, new)
    if not destination.exists() or destination.read_text() != text:
        destination.write_text(text)
    return destination


def prepare_local_patches(source, directory):
    """Validate the applied prefix before extending an overlapping patch series."""
    patches = sorted(directory.glob('*.patch'))
    paths = set()
    for patch in patches:
        for line in patch.read_text().splitlines():
            if line.startswith(('--- a/', '+++ b/')):
                name = line[6:].split('\t', 1)[0]
                target = source / name
                if not target.resolve().is_relative_to(source.resolve()):
                    raise ValueError('Patch target outside Mesa source: ' + name)
                paths.add(name)
    snapshot = {name: (source / name).read_bytes() if (source / name).is_file() else None
                for name in paths}

    def apply(tree, patch, direction):
        # GNU patch can append a zero-context new-file hunk to an existing
        # file even with --fuzz=0. Enforce the whole-file creation contract.
        sections = re.split(r'(?m)(?=^--- )', patch.read_text())
        for section in sections:
            lines = section.splitlines(True)
            if len(lines) < 3 or not lines[0].startswith('--- '):
                continue
            if re.match(r'@@ -0,0 \+\d+(?:,\d+)? @@', lines[2]):
                name = lines[1][6:].split('\t', 1)[0].strip()
                target = tree / name
                current = target.read_bytes() if target.is_file() else None
                added = ''.join(line[1:] for line in lines[3:]
                                if line.startswith('+')).encode('utf8')
                valid = current in (None, b'') if direction == '--forward' else current == added
                if not valid:
                    return subprocess.CompletedProcess([], 1, b'', b'new-file patch conflicts with existing content')
        return subprocess.run(['patch', '--batch', '--fuzz=0', '-p1', '-i', str(patch), direction],
                              cwd=tree, capture_output=True)

    prefix = None
    # A later patch can change an earlier hunk's context. Reverse the entire
    # candidate prefix in an isolated tree, then reapply it and compare bytes.
    for count in range(len(patches), -1, -1):
        with tempfile.TemporaryDirectory(prefix='pearl-mesa-patches-') as scratch:
            tree = Path(scratch)
            for name, data in snapshot.items():
                target = tree / name
                target.parent.mkdir(parents=True, exist_ok=True)
                if data is not None:
                    target.write_bytes(data)
            if any(apply(tree, patch, '--reverse').returncode
                   for patch in reversed(patches[:count])):
                continue
            if any(apply(tree, patch, '--forward').returncode for patch in patches[:count]):
                continue
            rebuilt = {name: (tree / name).read_bytes() if (tree / name).is_file() else None
                       for name in paths}
            if rebuilt != snapshot:
                continue
            if any(apply(tree, patch, '--forward').returncode for patch in patches[count:]):
                continue
            prefix = count
            break
    if prefix is None:
        raise RuntimeError('Mesa source does not match an exact prefix of the local patch series')
    for name, data in snapshot.items():
        current = (source / name).read_bytes() if (source / name).is_file() else None
        if current != data:
            raise RuntimeError('Mesa source changed during patch validation: ' + name)
    for patch in patches[prefix:]:
        result = apply(source, patch, '--forward')
        if result.returncode:
            raise RuntimeError('Validated Mesa patch failed: ' + str(patch) + '\n' +
                               result.stdout.decode('utf8', 'replace') + result.stderr.decode('utf8', 'replace'))
    return [{'patch': str(patch.relative_to(ROOT)),
             'sha256': hashlib.sha256(patch.read_bytes()).hexdigest()} for patch in patches]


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
    applied = prepare_local_patches(src, ROOT/'build/pearl-mesa')
    (work/'mesa-local-patches.json').write_text(json.dumps(applied,indent=2)+'\n')
    abi=ROOT/'application/include/lk'
    target=['-target','arm64-apple-ios16.0','-isysroot',str(sdk)]
    shim_source = prepare_drm_source(shim/'drm_darwin.c', shimout/'drm_darwin.c')
    run([cc,*target,'-O2','-Wall','-Wextra','-fPIC','-I'+str(shim/'include'),'-I'+str(src/'include'),'-I'+str(abi),'-c',shim_source,'-o',shimout/'drm_darwin.o'])
    run([bindir/'llvm-ar','rcs',shimout/'libdrm_darwin.a',shimout/'drm_darwin.o'])
    pc=(shim/'pkgconfig/libdrm.pc.in').read_text().replace('@PREFIX@',str(shim)).replace('@LIBDIR@',str(shimout));(shimout/'pkgconfig/libdrm.pc').write_text(pc)
    flags=target+['-I'+str(shim/'include'),'-UHAVE___BUILTIN_ADD_OVERFLOW_P','-UHAVE___BUILTIN_SUB_OVERFLOW_P']
    link=flags+['-fuse-ld=lld','-B'+str(bindir),'-Wl,-adhoc_codesign','-Wl,-S','-Wl,-x']
    def literal(value):return "'"+str(value).replace('\\','\\\\').replace("'","\\'")+"'"
    def array(values):return '['+', '.join(map(literal,values))+']'
    cross=work/'mesa-ios.cross'
    cross_text='[binaries]\nc = '+array([cc])+'\ncpp = '+array([cc,'--driver-mode=g++'])+'\nobjc = '+array([cc])+'\nar = '+literal(bindir/'llvm-ar')+'\nstrip = '+literal(bindir/'llvm-strip')+'\npkg-config = '+literal(shutil.which('pkg-config'))+'\n[host_machine]\nsystem = \'darwin\'\nsubsystem = \'ios\'\ncpu_family = \'aarch64\'\ncpu = \'arm64\'\nendian = \'little\'\n[properties]\nneeds_exe_wrapper = true\npkg_config_libdir = '+array([shimout/'pkgconfig'])+'\n[built-in options]\nc_args = '+array(flags)+'\ncpp_args = '+array(flags+['-stdlib=libc++'])+'\nobjc_args = '+array(flags)+'\nc_link_args = '+array(link)+'\ncpp_link_args = '+array(link+['-stdlib=libc++'])+'\nobjc_link_args = '+array(link)+'\n'
    # Only touch the cross file when it actually changes: rewriting it bumps its mtime, ninja then
    # re-runs meson, and a regression in meson's own dependencies fails the build for no reason.
    if not cross.exists() or cross.read_text()!=cross_text:cross.write_text(cross_text)
    if not (out/'build.ninja').exists():
        options=['-Dvulkan-drivers=panfrost','-Dgallium-drivers=','-Dplatforms=','-Dllvm=disabled','-Dmesa-clc=system','-Dprecomp-compiler=system','-Dglx=disabled','-Degl=disabled','-Dgbm=disabled','-Dopengl=false','-Dgles1=disabled','-Dgles2=disabled','-Dshared-glapi=disabled','-Dtools=','-Dvideo-codecs=','-Dvulkan-layers=','-Dxmlconfig=disabled','-Dshader-cache=disabled','-Dvalgrind=disabled','-Dlibunwind=disabled','-Dlmsensors=disabled','-Dzstd=disabled','-Dexpat=disabled','-Dbuild-tests=false','-Dbuildtype=release','-Db_ndebug=true']
        run(['meson','setup',out,src,'--cross-file',cross,'--wrap-mode=nodownload',*options])
    # Avoid dynamic_lookup during feature detection: it makes missing APIs look present.
    env['CCC_OVERRIDE_OPTIONS']='# +-Wl,-undefined,dynamic_lookup'
    run(['ninja','-C',out,'-j'+str(args.jobs),'src/panfrost/vulkan/libvulkan_panfrost.dylib'])
    run(['python3',frozen/'mesa-build/fix-weak-imports.py',out/'src/panfrost/vulkan/libvulkan_panfrost.dylib'])
    print('PanVK iOS library built; device execution and Metal integration pending.',flush=True)


if __name__=='__main__':main()
