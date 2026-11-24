#!/usr/bin/env python3
"""Build a finite Pearl Vulkan compute/import/clear/triangle test, without deployment."""
import argparse
import hashlib
import importlib.util
import json
import plistlib
from pathlib import Path
import shutil
import subprocess
import zlib
import zipfile

ROOT=Path(__file__).resolve().parents[1]
MAIN=r'''
#include <fcntl.h>
#include <errno.h>
#include <stdint.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <mach/mach.h>
#include <mach/task_info.h>
#include <IOKit/IOKitLib.h>
#include "usertest.h"
int console=2;
void (*pearl_test_log)(const char *);
void say(const char *fmt,...){
 char line[2048];va_list ap;va_start(ap,fmt);vsnprintf(line,sizeof(line),fmt,ap);va_end(ap);
 struct task_vm_info info={0};mach_msg_type_number_t n=TASK_VM_INFO_COUNT;
 if(task_info(mach_task_self(),TASK_VM_INFO,(task_info_t)&info,&n)==KERN_SUCCESS)
  {size_t used=strlen(line);snprintf(line+used,sizeof(line)-used," [footprint=%lluKiB resident=%lluKiB]",(unsigned long long)(info.phys_footprint/1024),(unsigned long long)(info.resident_size/1024));}
 if(console>=0)dprintf(console,"%s\n",line);if(pearl_test_log)pearl_test_log(line);
}
/* XNU8796 kern_memorystatus.h: commands7/8,16-byte v1 properties, MB units.
 * Only this finite root test's PID is changed; fatal limits remain enabled. */
struct pearl_memlimits {int32_t active;uint32_t active_attr;int32_t inactive;uint32_t inactive_attr;};
_Static_assert(sizeof(struct pearl_memlimits)==16,"memorystatus v1 ABI");
extern int memorystatus_control(uint32_t,int32_t,uint32_t,void *,size_t);
static int prepare_memory_limit(void){
 struct pearl_memlimits before={0},limit={512,1,512,1},after={0};
 int32_t pid=getpid();
 if(memorystatus_control(8,pid,0,&before,sizeof(before))){say("Pearl Vulkan memory query failed errno=%d",errno);return -1;}
 say("Pearl Vulkan old memory limits active=%d/%x inactive=%d/%x MiB",before.active,before.active_attr,before.inactive,before.inactive_attr);
 if(memorystatus_control(7,pid,0,&limit,sizeof(limit))){say("Pearl Vulkan memory limit update failed errno=%d",errno);return -1;}
 if(memorystatus_control(8,pid,0,&after,sizeof(after))||after.active!=512||after.inactive!=512||after.active_attr!=1||after.inactive_attr!=1){
  say("Pearl Vulkan memory limit readback failed errno=%d active=%d/%x inactive=%d/%x",errno,after.active,after.active_attr,after.inactive,after.inactive_attr);return -1;
 }
 say("Pearl Vulkan memory limits verified active=512 inactive=512 MiB fatal=1");return 0;
}
extern int pearl_check_sensors(void);
int main(void){
 int fd=open("/dev/console",O_WRONLY);if(fd>=0)console=fd;
#ifdef PEARL_RESTORE_SYSTEM_APPS
 alarm(600); /* Verified original bundles total about 511 MB. */
#else
 alarm(240);
#endif
 say("Pearl Vulkan functional test start pid=%d",getpid());
 if(prepare_memory_limit())return 125;
 if(pearl_check_sensors())say("Pearl sensor queue check incomplete; see per-service results");
 extern int pearl_install_app(void);
 unsigned metalReady=0;
 for(unsigned i=0;i<180;++i){
  io_service_t service=IOServiceGetMatchingService(MACH_PORT_NULL,IOServiceMatching("MaliService"));
  if(service){IOObjectRelease(service);extern int pearl_install_metal(void);if(pearl_install_metal()){say("Pearl Metal install/selftest failed");return 127;}metalReady=1;break;}
  if(i%15==0)say("Pearl Vulkan waiting for GPU selftest/service seconds=%u",i);
  sleep(1);
 }
 if(pearl_install_app()){say("Pearl GPU app installation/registration failed");return 126;}
#ifdef PEARL_RESTORE_SYSTEM_APPS
 extern int pearl_restore_system_apps(void);
 int systemAppsResult=pearl_restore_system_apps();
 if(systemAppsResult)say("Pearl original system-app registration incomplete; see per-app verification results");
#endif
 if(!metalReady){say("Pearl Vulkan functional test result=124 (GPU service unavailable)");return 124;}
#ifdef PEARL_RESTORE_SYSTEM_APPS
 if(systemAppsResult)return 128;
#endif
 say("Pearl GPU app ready: open Pearl GPU test from the desktop");if(fd>=0)close(fd);return 0;
}
'''

def augment_launchd_cache(original, job):
    cache=plistlib.loads(original)
    if not isinstance(cache,dict) or cache.get('VersionNumber')!=7 or not isinstance(cache.get('LaunchDaemons'),dict):
        raise ValueError('unsupported launchd cache schema')
    path='/System/Library/LaunchDaemons/org.pearl.gpu-test.plist'
    if path in cache['LaunchDaemons']:
        if cache['LaunchDaemons'][path]!=job:raise ValueError('conflicting GPU job in launchd cache')
        return original
    updated={**cache,'LaunchDaemons':{**cache['LaunchDaemons'],path:job}}
    encoded=plistlib.dumps(updated,fmt=plistlib.FMT_BINARY,sort_keys=False)
    restored=plistlib.loads(encoded);assert restored['LaunchDaemons'].pop(path)==job
    if restored!=cache:raise ValueError('launchd cache merge changed existing content')
    return encoded


def main():
    ap=argparse.ArgumentParser(description=__doc__);ap.add_argument('--sdk',type=Path,required=True);ap.add_argument('--compiler',type=Path,default=Path('/usr/bin/clang-23'));ap.add_argument('--bundle',action='store_true',help='emit compressed opt-in XNU VFS installation assets');ap.add_argument('--launchd-cache',type=Path,help='merge finite test into a captured Version7 cache with immutable backup');ap.add_argument('--previous-test',type=Path,help='include exact previous test for backed-up atomic upgrade');ap.add_argument('--previous-registrar',type=Path,help='include exact prior registrar for versioned upgrade');ap.add_argument('--previous-app',type=Path,help='include exact prior GUI for safe atomic replacement');ap.add_argument('--metal-bundle',type=Path,help='install verified Metal bundle and run finite selftest;publication stays disabled');ap.add_argument('--metal-diagnostic',action='store_true',help='diagnose the already installed exact bundle with stderr routed to console');ap.add_argument('--restore-system-apps',action='store_true',help='register verified original 20H392 staged apps through the existing root job');args=ap.parse_args()
    if args.metal_bundle and not args.bundle:ap.error('--metal-bundle requires --bundle')
    if args.metal_diagnostic and not args.metal_bundle:ap.error('--metal-diagnostic requires --metal-bundle')
    if args.restore_system_apps and args.metal_diagnostic:ap.error('--restore-system-apps uses the normal registrar, not --metal-diagnostic')
    if args.previous_test and not (args.bundle and args.launchd_cache):ap.error('--previous-test requires --bundle and --launchd-cache')
    if args.previous_registrar and not args.previous_test:ap.error('--previous-registrar requires --previous-test')
    work=ROOT/'out/pearl';ref=work/'malimetal-source/usertest';src=work/'gpu-usertest-src';out=work/'gpu-userspace';out.mkdir(exist_ok=True)
    if not src.exists():shutil.copytree(ref,src)
    (src/'pearl-main.c').write_text(MAIN)
    (src/'pearl-test-common.h').write_text(MAIN[:MAIN.index('int main(void)')])
    original=(ref/'vk_test.c').read_text();s=original.replace('/private/var/evb10/libvulkan_panfrost.dylib','/usr/lib/libpearl-panvk.dylib').replace('/private/var/evb10/libtiny.dylib','/usr/lib/libpearl-tiny.dylib')
    # Keep functional pass/fail; skip optional full-screen/CPU timing workloads.
    a=s.index('   if (!gfx)\n      vk_bench(');b=s.index('   destroy_device(dev, NULL);',a);s=s[:a]+s[b:]
    loader='   DLOAD(cmd_dispatch, vkCmdDispatch)'
    if s.count(loader)!=1:raise ValueError('unexpected Vulkan dispatch loader')
    s=s.replace(loader,loader+'\n   DLOAD(cmd_host_barrier, vkCmdPipelineBarrier)')
    for command in ['cb','cb2']:
        marker=f'cmd_dispatch({command}, COUNT / 64, 1, 1);'
        if s.count(marker)!=1:raise ValueError('unexpected compute dispatch: '+command)
        s=s.replace(marker,marker+f'\n      pearl_compute_host_read_barrier(cmd_host_barrier, {command});')
    # Graphics modes branch after queue creation and before any compute BO/work.
    queue_marker='   get_queue(dev, family, 0, &queue);'
    if s.count(queue_marker)!=1:raise ValueError('unexpected Vulkan queue setup')
    branch='''
   if(pearl_test_mode==1||pearl_test_mode==2){
      say("vk-test: independent graphics mode=%u",pearl_test_mode);
      int graphics=pearl_test_mode==2?vk_pyramid(gdpa,dev,queue,family,&mem):vk_gfx(gdpa,dev,queue,family,&mem);
      destroy_device(dev,NULL);return graphics;
   }
'''
    s=s.replace(queue_marker,queue_marker+branch)
    s='#include "compute-sync.h"\nextern unsigned pearl_test_mode;\nint vk_pyramid(PFN_vkGetDeviceProcAddr,VkDevice,VkQueue,uint32_t,const VkPhysicalDeviceMemoryProperties *);\n'+s
    shutil.copy2(ROOT/'build/pearl-gpu-app/compute-sync.h',src/'compute-sync.h')
    (src/'vk_test.c').write_text(s)
    gfx=(ref/'vk_gfx.c').read_text()
    marker='   return bad ? 1 : 0;'
    if gfx.count(marker)!=1:raise ValueError('unexpected graphics readback source')
    gfx='extern void pearl_gpu_present(const void *,unsigned,unsigned) __attribute__((weak_import));\n'+gfx.replace(marker,'   if (pearl_gpu_present) pearl_gpu_present((const void *)px,W,H);\n'+marker)
    specification=importlib.util.spec_from_file_location('pyramid_build',ROOT/'build/pearl-gpu-app/pyramid-build.py')
    pyramid=importlib.util.module_from_spec(specification);specification.loader.exec_module(pyramid)
    pyramid.generate_geometry(src,ROOT/'build/pearl-gpu-app/pyramid.json')
    gfx+=pyramid.pyramid_source((ref/'vk_gfx.c').read_text())
    shutil.copy2(ROOT/'build/pearl-gpu-app/pyramid-math.h',src/'pyramid-math.h')
    shutil.copy2(ROOT/'build/pearl-gpu-app/frame-timing.h',src/'frame-timing.h')
    shutil.copy2(ROOT/'build/pearl-gpu-app/pyramid-row.h',src/'pyramid-row.h')
    (src/'vk_gfx.c').write_text(gfx)
    for shader,target in [('square.comp','vk_shader.inc'),('tri.vert','vk_tri_vert.inc'),('tri.frag','vk_tri_frag.inc')]:subprocess.run(['glslangValidator','-V','-x','-o',str(src/target),str(src/'shaders'/shader)],check=True)
    for shader,target in [('pyramid.vert','vk_pyramid_vert.inc'),('pyramid.frag','vk_pyramid_frag.inc')]:subprocess.run(['glslangValidator','-V','-x','-o',str(src/target),str(src/shader)],check=True)
    cc=args.compiler.resolve();sdk=args.sdk.resolve()
    common=[str(cc),'-target','arm64-apple-ios16.0','-isysroot',str(sdk),'-O2','-Wall','-Wextra','-Werror','-fuse-ld=lld','-B'+str(cc.parent),'-Wl,-adhoc_codesign']
    # The GUI runs the actual Vulkan tests on a worker, and shows GPU readback.
    app=out/'PearlGPUTest.app';app.mkdir(exist_ok=True)
    include=['-I'+str(work/'mesa-source/include'),'-I'+str(src)]
    subprocess.run(common+include+['-fobjc-arc',str(ROOT/'build/pearl-gpu-app/main.m'),str(src/'vk_test.c'),str(src/'vk_gfx.c'),'-framework','IOKit','-framework','UIKit','-framework','Foundation','-framework','CoreFoundation','-framework','CoreGraphics','-framework','QuartzCore','-o',str(app/'gpu-test')],check=True)
    info={'CFBundleIdentifier':'org.pearl.GPUTest','CFBundleName':'Pearl GPU Test','CFBundleDisplayName':'Pearl GPU 测试','CFBundleExecutable':'gpu-test','CFBundlePackageType':'APPL','CFBundleVersion':'1','CFBundleShortVersionString':'1.0','MinimumOSVersion':'16.0','LSRequiresIPhoneOS':True,'UIDeviceFamily':[1],'UILaunchScreen':{},'UIApplicationExitsOnSuspend':True,'UISupportedInterfaceOrientations':['UIInterfaceOrientationPortrait']}
    (app/'Info.plist').write_bytes(plistlib.dumps(info))
    entitlements={'application-identifier':'org.pearl.GPUTest','com.apple.private.memorystatus':True,'com.apple.private.security.no-container':True}
    (out/'app-entitlements.plist').write_bytes(plistlib.dumps(entitlements))
    subprocess.run(['/home/mytiantian/theos/toolchain/linux/iphone/bin/ldid','-S'+str(out/'app-entitlements.plist'),str(app/'gpu-test')],check=True)
    registration={'ApplicationType':'System','BundleNameIsLocalized':True,'CFBundleIdentifier':info['CFBundleIdentifier'],'CodeInfoIdentifier':info['CFBundleIdentifier'],'CompatibilityState':0,'IsContainerized':False,'IsDeletable':False,'Path':'/Applications/PearlGPUTest.app','IsAdHocSigned':True,'LSInstallType':1,'Entitlements':entitlements,'EnvironmentVariables':{'HOME':'/var/mobile','CFFIXED_USER_HOME':'/var/mobile','TMPDIR':'/var/tmp'},'_LSBundlePlugins':{}}
    (out/'app-registration.plist').write_bytes(plistlib.dumps(registration))
    assets=[]
    for label,path in [('executable',app/'gpu-test'),('info',app/'Info.plist'),('registration',out/'app-registration.plist')]:
        raw=path.read_bytes();assets.append('static const unsigned char pearl_app_'+label+'[]={'+','.join(str(x) for x in raw)+'};')
    if args.previous_app:
        previous=args.previous_app.read_bytes()
        gui_versions={'f310abf0009d9da9668efba7681e656e6b565b77fe417136e5aa37ae4201972e':1,'e5f3551b4128b08b4045c033e6f34d33f83244e2d1d83717458f477e5f5d3437':2,'8367a071f6a9954f788e02c17b6d9bc86ce198a714e51d037010838c34bdae47':3,'c6b9755cabbcaaefe37edf5f8cd1b21edc1a2caace3cb608b78577f009b74200':4,'b551b628131e780b21098fae1e3348c183aaf3301497b77c9e57150d7299b07d':5,'738e609cfb9d6630d086fd69b7bcc43be81986893950b7efacf0c609503d6b97':6}
        if hashlib.sha256(previous).hexdigest() not in gui_versions:raise ValueError('unknown previous GUI executable')
        previous_gui_version=gui_versions[hashlib.sha256(previous).hexdigest()]
        assets.append('#define PEARL_APP_HAS_PREVIOUS 1')
        assets.append('#define PEARL_APP_PREVIOUS_VERSION '+str(previous_gui_version))
        assets.append('static const unsigned char pearl_app_previous_executable[]={'+','.join(str(x) for x in previous)+'};')
    else:assets.append('#define PEARL_APP_HAS_PREVIOUS 0')
    shutil.copy2(ROOT/'build/pearl-metal/install.h',src/'pearl-metal-install.h')
    if args.metal_bundle:
        metal=args.metal_bundle.resolve();record=json.loads((metal.parent/'build.json').read_text())
        assert record['success'] and not record['deployed'] and not record['hardware_verified']
        for label,name in [('executable','NativeMaliMetal'),('info','Info.plist')]:
            raw=(metal/name).read_bytes();assert hashlib.sha256(raw).hexdigest()==record['plugin'][name]['sha256']
            assert 0<len(raw)<=16*1024*1024
            if label=='executable':assert raw[:4]==b'\xcf\xfa\xed\xfe'
            else:assert plistlib.loads(raw)['NSPrincipalClass']=='NativeMaliMetalDevice'
            assets.append('static const unsigned char pearl_metal_'+label+'[]={'+','.join(str(x) for x in raw)+'};')
        assets.append('#define PEARL_METAL_HAS_BUNDLE 1')
    else:assets.append('#define PEARL_METAL_HAS_BUNDLE 0')
    (src/'pearl-app-assets.h').write_text('\n'.join(assets)+'\n')
    system_apps_record=None
    if args.restore_system_apps:
        spec=importlib.util.spec_from_file_location('pearl_system_apps',ROOT/'build/pearl-system-apps/prepare.py')
        system_apps=importlib.util.module_from_spec(spec);spec.loader.exec_module(system_apps)
        system_apps_output=work/'system-apps-restore/linked'
        system_apps_record=system_apps.prepare(work/'userland-audit/staged-app-inventory.json',system_apps_output,sdk,compile_tool=False)
    if args.metal_diagnostic:
        entry=record['plugin']['NativeMaliMetal'];expected=bytes.fromhex(entry['sha256'])
        (src/'pearl-metal-expected.h').write_text('#define PEARL_METAL_EXPECTED_BYTES '+str(entry['bytes'])+'\nstatic const unsigned char pearl_metal_expected_sha256[]={'+','.join(map(str,expected))+'};\n')
        root_sources=[str(ROOT/'build/pearl-metal/diagnose.c')]
    else:root_sources=['-fobjc-arc',str(src/'pearl-main.c'),str(ROOT/'build/pearl-gpu-app/install.m'),str(ROOT/'build/pearl-sensors/check.m'),str(ROOT/'build/pearl-sensors/audit-eventsystem.m')]
    if args.restore_system_apps:
        root_sources+=['-DPEARL_RESTORE_SYSTEM_APPS=1','-I'+str(system_apps_output),str(ROOT/'build/pearl-system-apps/register.m')]
    subprocess.run(common+include+root_sources+['-framework','IOKit','-framework','Foundation','-framework','MobileCoreServices','-framework','CoreMotion','-o',str(out/'gpu-test')],check=True)
    registrar_entitlements={'platform-application':True,'com.apple.private.mobileinstall.allowedSPI':['InstallForLaunchServices'],'com.apple.private.coreservices.can-register-install-results':True,'com.apple.private.coreservices.can-send-install-notifications':True,'com.apple.private.coreservices.canmapbundleidtouuid':True,'com.apple.private.coreservices.canmaplsdatabase':True,'com.apple.private.coreservices.lsaw':True}
    registrar_entitlements['com.apple.hid.system.user-access-service']=True
    registrar_entitlements['com.apple.private.hid.client.event-monitor']=True
    (out/'registrar-entitlements.plist').write_bytes(plistlib.dumps(registrar_entitlements))
    subprocess.run(['/home/mytiantian/theos/toolchain/linux/iphone/bin/ldid','-S'+str(out/'registrar-entitlements.plist'),str(out/'gpu-test')],check=True)
    subprocess.run(common+['-dynamiclib','-install_name','/usr/lib/libpearl-tiny.dylib',str(src/'tiny.c'),'-o',str(out/'libtiny.dylib')],check=True)
    shutil.copy2(work/'mesa-ios/src/panfrost/vulkan/libvulkan_panfrost.dylib',out/'libvulkan_panfrost.dylib')
    files={}
    for name in ['gpu-test','libtiny.dylib','libvulkan_panfrost.dylib']:
        p=out/name;files[p.name]={'bytes':p.stat().st_size,'sha256':hashlib.sha256(p.read_bytes()).hexdigest()}
    manifest={'minimum_ios':'16.0','tests':['Vulkan device/compute','host-pointer import','independent 2D clear/triangle with pixel readback','3D rotating tetrahedron1080x820 with depth testing and20-second per-frame readback validation'],'hardware_verified':False,'deployed':False,'files':files}
    manifest['app']={'path':'/Applications/PearlGPUTest.app','bundle_id':info['CFBundleIdentifier'],'executable_sha256':hashlib.sha256((app/'gpu-test').read_bytes()).hexdigest(),'executable_bytes':(app/'gpu-test').stat().st_size,'info_sha256':hashlib.sha256((app/'Info.plist').read_bytes()).hexdigest(),'manual_start':True,'one_test_per_launch':True,'readback_image':[64,64],'test_log':'~/Library/Logs/PearlGPU.log','registration':'signed finite root installer; registration dictionary and exact proxy URL readback','entitlements':entitlements,'hardware_verified':False}
    manifest['compute_host_read_dependency']='compute shader writes -> host reads before fence, both normal and imported buffers'
    manifest['GUI_atomic_upgrade_previous_sha256']=hashlib.sha256(args.previous_app.read_bytes()).hexdigest() if args.previous_app else None
    manifest['graphics_modes']={'independent_2D':True,'independent_3D':True,'pyramid_duration_seconds':20,'pyramid_image':[1080,820],'physical_panel_area_fraction':1/3,'depth_format':'D32_SFLOAT','CPU_reference_validation':True,'target_pacing_hz':30,'stage_wall_timing':True,'hardware_verified':False}
    if system_apps_record is not None:
        manifest['system_apps_restore']={'firmware_version':system_apps_record['firmware_version'],'firmware_build':system_apps_record['firmware_build'],'apps':len(system_apps_record['apps']),'plugins':sum(len(a['plugins']) for a in system_apps_record['apps']),'header_sha256':system_apps_record['header_sha256'],'native_registration_only':True,'original_packages_modified':False,'user_data_moved':False,'existing_launchd_job_reused':True,'hardware_verified':False}
    if args.metal_bundle:manifest['metal_bundle']={'build':record,'finite_selftest_after_MaliService':True,'accelerator_publication':False,'registrar_archive_section':'__DATA,__pearl_install'}
    if args.bundle:
        job={'Label':'org.pearl.gpu-test','ProgramArguments':['/usr/libexec/gpu-test'],'RunAtLoad':True,'LaunchOnlyOnce':True,'UserName':'root','ProcessType':'Background','StandardOutPath':'/dev/console','StandardErrorPath':'/dev/console'}
        plist=plistlib.dumps(job);(out/'org.pearl.gpu-test.plist').write_bytes(plist)
        entries=[('/usr/lib/libpearl-tiny.dylib',(out/'libtiny.dylib').read_bytes(),0o644),('/usr/lib/libpearl-panvk.dylib',(out/'libvulkan_panfrost.dylib').read_bytes(),0o644),('/usr/libexec/gpu-test',(out/'gpu-test').read_bytes(),0o755),('/System/Library/LaunchDaemons/org.pearl.gpu-test.plist',plist,0o644)]
        if args.launchd_cache:
            original=args.launchd_cache.read_bytes();updated=augment_launchd_cache(original,job)
            (out/'launchd-gpu.plist').write_bytes(updated)
            entries.extend([('/System/Library/xpc/launchd.plist.pearl-original',original,0o644),('/System/Library/xpc/launchd.plist.pearl-gpu',updated,0o644)])
        if args.previous_test:
            previous=args.previous_test.read_bytes()
            if hashlib.sha256(previous).hexdigest()!='1226fa674407ca0a92f8ea9c29528bc4f942f614855e935363349072b70938dc':raise ValueError('unknown previous GPU test')
            entries.append(('/usr/libexec/gpu-test.pearl-original',previous,0o755))
            manifest['atomic_test_upgrade']={'previous_sha256':hashlib.sha256(previous).hexdigest(),'backup':'/usr/libexec/gpu-test.pearl-original','stage':'/usr/libexec/gpu-test.pearl-stage-v2'}
        if args.previous_registrar:
            previous=args.previous_registrar.read_bytes()
            digest=hashlib.sha256(previous).hexdigest()
            versions={'8d39bfb6c7fd2e4e7f359c7e9a2c221e21a126ff8ca6c039742c3e698ee1f923':('v2','v3'),'0af7c0afe0f9ef1efd54a12ae7cc22650a6f06d694f826e7736d99b24f836941':('v3','v4'),'741c0a3ee7edebeb84438d040297130ef6b6254ce8080946225051f1370679dd':('v4','v5'),'aeb3b4be7712ca169d74623a068fca062da4e18760706cca08f5d8bdcda57a0d':('v5','v6'),'05ff728c744177997711bc2a8b9567e34821844787bb2ac6185b1f5af85a322f':('v6','v7'),'f58b2b6085d618e909ca7d9ef85ef572bea6be36c261d5e616e0681eff25a3cc':('v7','v8'),'a43ec224cfeff067c49a61209eed80f64ff26075cb2b7fe6cef7e81b56abdfab':('v8','v9'),'c8d9f354b3cd48243dccd20d8df862c58f56834c998bb6eda6de953e5b39c354':('v9','v10'),'ec3c57188859e79c69e1ef428247428753e7c918cce5b95924e504781017a710':('v10','v11'),'d50fa3efeef536a2ad6c737127400b87b2ba873c786b0228803815f9c21009c9':('v15','v16'),'f77946292c741789dfa2cf49923a27840f01b4e043203273d6907d26685d36d3':('v12','v13'),'5e573251d236763fda25d41a6af205efca34ab114dd284b2a21356014653ba76':('v13','v14'),'c83576907cdcc7cd2242f082fca40d8ce8e1a3d2ea57f82116f5b3052098e96c':('v16','v17')}
            if digest not in versions:raise ValueError('unknown previous app registrar')
            backup_version,stage_version=versions[digest]
            backup='/usr/libexec/gpu-test.pearl-'+backup_version+'-original'
            stage='/usr/libexec/gpu-test.pearl-stage-'+stage_version
            entries.append((backup,previous,0o755))
            manifest['atomic_test_upgrade']={'previous_sha256':digest,'backup':backup,'stage':stage,'first_backup_retained':'/usr/libexec/gpu-test.pearl-original'}
        source=['/* Generated by prepare-pearl-gpu-test.py --bundle. */','#include <lk/pearl_gpu_assets.h>']
        descriptors=[];receipt=[]
        for i,(path,raw,mode) in enumerate(entries):
            data=zlib.compress(raw,9);assert zlib.decompress(data)==raw
            # A large userland installer is data, not early kernel text. Keep
            # its archive after executable segments so it cannot displace
            # early entry/C code across bootstrap translation boundaries.
            archive_section='__attribute__((section("__DATA,__pearl_install"))) ' if args.metal_bundle and (i==2 or i==7 and len(data)>1024*1024) else ''
            source.append(archive_section+'static const unsigned char asset%d[] = {'%i)
            source.extend(','.join('0x%02x'%v for v in data[at:at+32])+',' for at in range(0,len(data),32));source.append('};')
            descriptors.append('{"%s",asset%d,%d,%d,%d}'%(path,i,len(data),len(raw),mode))
            receipt.append({'path':path,'bytes':len(raw),'sha256':hashlib.sha256(raw).hexdigest(),'compressed_bytes':len(data),'mode':oct(mode)})
        source.append('static const struct pearl_gpu_asset assets[] = {'+','.join(descriptors)+'};')
        source.append('unsigned pearl_gpu_bundle(const struct pearl_gpu_asset **out){*out=assets;return %d;}'%len(entries))
        (out/'pearl_gpu_bundle.c').write_text('\n'.join(source)+'\n')
        if args.metal_bundle:
            metal_entries=[('/System/Library/Extensions/NativeMaliMetal.bundle/NativeMaliMetal',(metal/'NativeMaliMetal').read_bytes(),0o755),
                           ('/System/Library/Extensions/NativeMaliMetal.bundle/Info.plist',(metal/'Info.plist').read_bytes(),0o644)]
            msource=['/* Generated by prepare-pearl-gpu-test.py --bundle --metal-bundle. */','#include <lk/pearl_gpu_assets.h>']
            mdescriptors=[];mreceipt=[]
            for i,(path,raw,mode) in enumerate(metal_entries):
                data=zlib.compress(raw,9);assert zlib.decompress(data)==raw
                msource.append('__attribute__((section("__DATA,__pearl_metal"))) static const unsigned char metal_asset%d[] = {'%i)
                msource.extend(','.join('0x%02x'%v for v in data[at:at+32])+',' for at in range(0,len(data),32));msource.append('};')
                mdescriptors.append('{"%s",metal_asset%d,%d,%d,%d}'%(path,i,len(data),len(raw),mode))
                mreceipt.append({'path':path,'bytes':len(raw),'sha256':hashlib.sha256(raw).hexdigest(),'compressed_bytes':len(data),'mode':oct(mode)})
            msource.append('static const struct pearl_gpu_asset metal_assets[] = {'+','.join(mdescriptors)+'};')
            msource.append('unsigned pearl_metal_bundle(const struct pearl_gpu_asset **out){*out=metal_assets;return %d;}'%len(metal_entries))
            (out/'pearl_metal_bundle.c').write_text('\n'.join(msource)+'\n')
            manifest['metal_vfs_bundle']=mreceipt
        if args.launchd_cache:
            raw=args.launchd_cache.read_bytes();data=zlib.compress(raw,9);assert zlib.decompress(data)==raw
            lsource=['/* Generated by prepare-pearl-gpu-test.py --bundle --launchd-cache. */','#include <lk/pearl_gpu_assets.h>']
            lsource.append('__attribute__((section("__DATA,__pearl_launchd"))) static const unsigned char launchd_cache_data[] = {')
            lsource.extend(','.join('0x%02x'%v for v in data[at:at+32])+',' for at in range(0,len(data),32));lsource.append('};')
            lsource.append('static const struct pearl_gpu_asset launchd_assets[] = {{"/System/Library/xpc/launchd.plist",launchd_cache_data,%d,%d,0644}};'%(len(data),len(raw)))
            lsource.append('unsigned pearl_launchd_cache(const struct pearl_gpu_asset **out){*out=launchd_assets;return 1;}')
            (out/'pearl_launchd_cache.c').write_text('\n'.join(lsource)+'\n')
            manifest['launchd_cache_bundle']=[{'path':'/System/Library/xpc/launchd.plist','bytes':len(raw),'sha256':hashlib.sha256(raw).hexdigest(),'compressed_bytes':len(data),'mode':oct(0o644)}]
        manifest['vfs_bundle']=receipt;manifest['metal_diagnostic_existing_bundle']=args.metal_diagnostic;manifest['opt_in_bootarg']='mali-test=1';manifest['finite_timeout_seconds']=600 if args.restore_system_apps else 240
        manifest['test_only_memory_limit_MiB']=512;manifest['fatal_memory_limit']=True;manifest['memory_limit_readback_required']=True
    with zipfile.ZipFile(out/'PearlGPUTest.ipa','w',zipfile.ZIP_DEFLATED) as archive:
        for path in sorted(app.iterdir()):archive.write(path,'Payload/PearlGPUTest.app/'+path.name)
    (out/'manifest.json').write_text(json.dumps(manifest,indent=2)+'\n')
    print('Functional test bundle built:',out,'(not deployed, no hardware result)')


if __name__=='__main__':main()
