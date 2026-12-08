#!/usr/bin/env python3
"""Build the pinned Pearl Metal runtime; outputs stay local, no device publication."""
import argparse,hashlib,io,json,os,shutil,subprocess,tarfile,tempfile
from pathlib import Path
ROOT=Path(__file__).resolve().parents[1]
RUNTIME='ed4d549635fe993e3a24c85a63727399521c3ef6'
PATCHES='d6ca6557039cf9e0c3a1d1a58c560f2e55e8e9bb'
def digest(p):return hashlib.sha256(p.read_bytes()).hexdigest()
def write_text_if_changed(p,text):
 if not p.exists() or p.read_text()!=text:p.write_text(text)
def apply_runtime_patch(source,receipt,patch,relative):
 state=json.loads(receipt.read_text());target=source/relative
 before=digest(target);assert before==state['files'][relative],relative
 applied=state.setdefault('pearl_local_patches',{})
 if patch.name in applied:
  item=applied[patch.name]
  assert item['sha256']==digest(patch) and item['after_sha256']==before,'Local runtime patch changed; inspect generated sources'
  return
 with tempfile.TemporaryDirectory(dir=receipt.parent) as tmp:
  staged=Path(tmp)/target.name
  subprocess.run(['patch','--batch','--fuzz=0','-o',str(staged),str(target),str(patch)],check=True)
  after=digest(staged);assert before!=after,'Runtime patch made no change'
  staged.replace(target)
 state['files'][relative]=after
 applied[patch.name]={'sha256':digest(patch),'file':relative,'before_sha256':before,'after_sha256':after}
 receipt.write_text(json.dumps(state,indent=2)+'\n')
def main():
 ap=argparse.ArgumentParser(description=__doc__)
 ap.add_argument('--sdk',required=True,type=Path)
 ap.add_argument('--runtime-source',required=True,type=Path)
 ap.add_argument('--upstream-reference',type=Path,default=ROOT/'out/pearl/adreno-metal-reference')
 ap.add_argument('--jobs',type=int,default=8)
 ap.add_argument('--prepare-only',action='store_true')
 ap.add_argument('--bridge-only',action='store_true')
 args=ap.parse_args();sdk=args.sdk.resolve();runtime=args.runtime_source.resolve();upstream=args.upstream_reference.resolve()
 work=ROOT/'out/pearl/metal';work.mkdir(parents=True,exist_ok=True);source=work/'metal2vulkan';out=work/'bridge';out.mkdir(exist_ok=True)
 def run(cmd,**kw):
  print('RUN',*map(str,cmd),flush=True);return subprocess.run(list(map(str,cmd)),check=True,**kw)
 def git(repo,*cmd):return subprocess.check_output(['git','-C',str(repo),*cmd])
 # A rebuilt runtime tree is reused as is, so the source repositories are only needed to extract the
 # first time: a frontend-only iteration must not require them to be present.
 assert (work/'source-manifest.json').exists() or git(runtime,'rev-parse','HEAD').decode().strip()==RUNTIME
 assert (work/'source-manifest.json').exists() or git(upstream,'rev-parse',PATCHES+'^{commit}').decode().strip()==PATCHES
 assert (sdk/'SDKSettings.json').is_file() and args.jobs>0
 frozen=ROOT/'out/pearl/malimetal-source';pins=json.loads((frozen/'sources.json').read_text())
 for name,sha in pins['files'].items():
  if name.startswith('metal-plugin/'):assert digest(frozen/name)==sha,name
 receipt=work/'source-manifest.json'
 if not receipt.exists():
  assert not source.exists(),'An incomplete source tree exists; inspect before retrying'
  archive=git(runtime,'archive','--format=tar',RUNTIME)
  source.mkdir()
  with tarfile.open(fileobj=io.BytesIO(archive)) as tar:tar.extractall(source,filter='data')
  patchdir=work/'patches';patchdir.mkdir(exist_ok=True);applied=[]
  paths=git(upstream,'ls-tree','-r','--name-only',PATCHES,'bridge/patches/').decode().splitlines()
  assert len(paths)==37
  for name in sorted(paths):
   target=patchdir/Path(name).name;target.write_bytes(git(upstream,'show',PATCHES+':'+name))
   run(['patch','-p1','--batch','-i',target],cwd=source)
   applied.append({'name':target.name,'sha256':digest(target)})
  # Preserve the tested reference's small memory pools for mobile clients.
  memory=source/'crates/metal2vulkan-runtime/src/memory.rs';text=memory.read_text()
  old='pub(super) const BLOCK_BYTES: u64 = 64 << 20;';assert text.count(old)==1
  memory.write_text(text.replace(old,'pub(super) const BLOCK_BYTES: u64 = 8 << 20;'))
  for name in ['0100-ycbcr-skip-unchanged-conversion.patch','0101-ycbcr-device-linear-filter.patch']:
   patch=frozen/'metal-plugin/m2v-patches'/name
   run(['patch','-p1','--batch','-i',patch],cwd=source)
   applied.append({'name':name,'sha256':digest(patch)})
  files={str(p.relative_to(source)):digest(p) for p in sorted(source.rglob('*')) if p.is_file()}
  receipt.write_text(json.dumps({'runtime_commit':RUNTIME,'upstream_patch_commit':PATCHES,'MaliMetal_commit':pins['commit'],'patches':applied,'pool_block_bytes':8<<20,'files':files},indent=2)+'\n')
 else:
  for name,sha in json.loads(receipt.read_text())['files'].items():assert digest(source/name)==sha,name
 apply_runtime_patch(source,receipt,ROOT/'build/pearl-metal/0006-shadow-copy-no-fill.patch',
                     'crates/metal2vulkan-runtime/src/shadow.rs')
 fixtures=source/'crates/metal2vulkan-validation/fixtures/public'
 for name,input_file in [('runtime_examples',fixtures/'examples/runtime_examples.ll'),('function_constant',fixtures/'kernel_function_constant_gate_fold.ll'),('scanout_convert',frozen/'metal-plugin/bridge/scanout_convert.ll')]:
  artifact=out/(name+'.air');staged=out/(name+'.air.next')
  run(['llvm-as',input_file,'-o',staged])
  if artifact.exists() and staged.read_bytes()==artifact.read_bytes():staged.unlink()
  else:staged.replace(artifact)
 manifest=out/'Cargo.toml'
 write_text_if_changed(manifest,'[package]\nname="pearl-metal-bridge"\nversion="0.1.0"\nedition="2024"\nrust-version="1.98"\n[workspace]\n[lib]\ncrate-type=["staticlib"]\npath='+json.dumps(str(frozen/'metal-plugin/bridge/NativeMetalBridge.rs'))+'\n[dependencies]\nmetal2vulkan={path='+json.dumps(str(source/'crates/metal2vulkan'))+',features=["ash"]}\nmetal2vulkan-runtime={path='+json.dumps(str(source/'crates/metal2vulkan-runtime'))+'}\nlibc="0.2"\nsha2={version="0.10",features=["asm"]}\n[profile.release]\npanic="unwind"\ndebug=1\nlto="fat"\ncodegen-units=1\n')
 env=os.environ.copy()
 for name in ['CCC_OVERRIDE_OPTIONS','LLVM_CONFIG','CLANG_BIN','CC','CXX']:env.pop(name,None)
 env.update({'NMB_FIXTURE_AIR':str(out/'runtime_examples.air'),'NMB_FC_AIR':str(out/'function_constant.air'),'NMB_SCANOUT_AIR':str(out/'scanout_convert.air'),'NMB_RUNTIME_ID':digest(receipt)[:32],'IPHONEOS_DEPLOYMENT_TARGET':'16.0','SDKROOT':str(sdk),'CC_aarch64_apple_ios':'/usr/bin/clang-23','AR_aarch64_apple_ios':'/usr/bin/llvm-ar','CFLAGS_aarch64_apple_ios':'-target arm64-apple-ios16.0 -isysroot '+str(sdk),'CARGO_TARGET_AARCH64_APPLE_IOS_LINKER':'/usr/bin/clang-23','CARGO_TARGET_DIR':str(out/'target')})
 if args.prepare_only:print('Pinned bridge sources prepared;not compiled or deployed',flush=True);return
 run(['cargo','+1.98.1','build','--offline','--release','--target','aarch64-apple-ios','--manifest-path',manifest,'--jobs',args.jobs],cwd=out,env=env)
 library=out/'target/aarch64-apple-ios/release/libpearl_metal_bridge.a';assert library.is_file()
 record={'success':True,'runtime_source_manifest_sha256':digest(receipt),'bridge_source_sha256':digest(frozen/'metal-plugin/bridge/NativeMetalBridge.rs'),'objects_source_sha256':digest(frozen/'metal-plugin/bridge/NativeMetalObjects.rs'),'library_sha256':digest(library),'library_bytes':library.stat().st_size,'deployment_target':'16.0','hardware_verified':False,'deployed':False}
 (work/'build.json').write_text(json.dumps(record,indent=2)+'\n');print(json.dumps(record),flush=True)
 if args.bridge_only:return
 bundle=work/'PearlMetal.bundle';bundle.mkdir(exist_ok=True)
 frontend=frozen/'metal-plugin/frontend'
 frontend_patch=ROOT/'build/pearl-metal/0001-sync-host-alpha-textures.patch'
 frontend_cache_patch=ROOT/'build/pearl-metal/0002-userspace-cache-line-size.patch'
 frontend_source=work/'NativeBridgeMetalFrontend.mm'
 with tempfile.TemporaryDirectory(dir=work) as tmp:
  # EL0 cannot read CTR_EL0 on this XNU (SCTLR_EL1.UCT is clear). Apply the
  # cache-line-size fix first, then the surface-sync patch, so both hunks land
  # on the same pinned upstream file.
  cache_staged=Path(tmp)/('cache-'+frontend_source.name)
  run(['patch','--batch','--fuzz=0','-o',cache_staged,frontend/frontend_source.name,frontend_cache_patch])
  staged=Path(tmp)/frontend_source.name
  run(['patch','--batch','--fuzz=0','-o',staged,cache_staged,frontend_patch])
  # The IOSurface must be locked before its address is used: the lock trap is what maps it into this
  # task on this kernel, and without it every surface import is refused (see 0003).
  locked=Path(tmp)/('locked-'+frontend_source.name)
  run(['patch','--batch','--fuzz=0','-o',locked,staged,ROOT/'build/pearl-metal/0003-iosurface-lock.patch'])
  staged=locked
  # The process's own footprint, in the telemetry table: a leak in the runtime or the driver
  # shows as a footprint that only grows (see 0004).
  memrep=Path(tmp)/('memrep-'+frontend_source.name)
  run(['patch','--batch','--fuzz=0','-o',memrep,staged,ROOT/'build/pearl-metal/0004-memory-report.patch'])
  staged=memrep
  # The telemetry rows lost the end of a degradation's reason at 90 characters, which is where
  # the reason a texture was given a shadow image lives (see 0005).
  wide=Path(tmp)/('wide-'+frontend_source.name)
  run(['patch','--batch','--fuzz=0','-o',wide,staged,ROOT/'build/pearl-metal/0005-telemetry-long-rows.patch'])
  staged=wide
  recent=Path(tmp)/('recent-'+frontend_source.name)
  run(['patch','--batch','--fuzz=0','-o',recent,staged,ROOT/'build/pearl-metal/0007-timeline-head.patch'])
  staged=recent
  staged.replace(frontend_source)
 run(['/usr/bin/clang-23','-target','arm64-apple-ios16.0','-isysroot',sdk,'-O2','-g0','-std=c++17','-nostdinc++','-isystem',sdk/'usr/include/c++/v1','-fobjc-arc','-Wall','-Wextra','-Wno-deprecated-declarations','-Wno-unused-parameter','-Wno-unused-variable','-Wno-unused-function','-Wno-unused-but-set-variable','-I'+str(frontend),'-I'+str(ROOT/'application/include'),'-bundle','-fuse-ld=lld','-B/usr/bin','-Wl,-adhoc_codesign','-Wl,-dead_strip','-Wl,-S','-Wl,-x','-x','objective-c++',ROOT/'build/pearl-metal/Plugin.mm',ROOT/'build/pearl-metal/CoreImageCompat.mm',frontend_source,'-x','none',library,'-lobjc','-lc++','-framework','Foundation','-framework','Metal','-framework','IOKit','-framework','IOSurface','-framework','ImageIO','-framework','CoreGraphics','-o',bundle/'PearlMetal'])
 import plistlib
 (bundle/'Info.plist').write_bytes(plistlib.dumps({'CFBundleIdentifier':'org.pearl.PearlMetal','CFBundleExecutable':'PearlMetal','CFBundlePackageType':'BNDL','CFBundleVersion':'1','CFBundleShortVersionString':'1.0','NSPrincipalClass':'PearlMetalDevice','MinimumOSVersion':'16.0'}))
 record['plugin']={str(p.relative_to(bundle)):{'bytes':p.stat().st_size,'sha256':digest(p)} for p in sorted(bundle.iterdir())}
 record['plugin_adapter_sha256']=digest(ROOT/'build/pearl-metal/Plugin.mm')
 record['probe_tests_sha256']=digest(ROOT/'build/pearl-metal/probe-tests.h')
 record['probe_check_sha256']=digest(ROOT/'build/pearl-metal/probe-check.h')
 record['runtime_local_patches']=json.loads(receipt.read_text()).get('pearl_local_patches',{})
 record['frontend_patch_sha256']=digest(frontend_patch)
 record['frontend_cache_patch_sha256']=digest(frontend_cache_patch)
 record['frontend_source_sha256']=digest(frontend_source)
 record['frontend_timeline_head_patch_sha256']=digest(ROOT/'build/pearl-metal/0007-timeline-head.patch')
 record['coreimage_adapter_sha256']=digest(ROOT/'build/pearl-metal/CoreImageCompat.mm')
 record['metal_options_sha256']=digest(ROOT/'build/pearl-metal/options.h')
 record['plugin_phase_header_sha256']=digest(ROOT/'build/pearl-metal/phase.h')
 record['scope']='backboardd, mediaserverd and wallpaper clients; compositor-only framebuffer options and telemetry; not installed'
 (work/'build.json').write_text(json.dumps(record,indent=2)+'\n');print(json.dumps(record),flush=True)
if __name__=='__main__':main()
