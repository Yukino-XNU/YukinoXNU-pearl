#!/usr/bin/env python3
"""Verify scoped launchd changes, signed diagnostics, and installer failure ordering."""
import copy
import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import runpy
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
PREPARE = runpy.run_path(str(ROOT / 'build/pearl-wallpaper/prepare-diagnostics.py'))


class WallpaperDiagnosticsTests(unittest.TestCase):
    def test_actual_critical_budget_survives_startup_logs(self):
        source = (ROOT / 'build/pearl-wallpaper/poster-diagnostics.m').read_text()
        start = source.index('static void recordCritical(')
        end = source.index('\n}\n', start) + 3
        limit = int(re.search(r'criticalMessages,\s*1,\s*__ATOMIC_RELAXED\)\s*<\s*(\d+)',
                              source).group(1))
        harness = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#define OS_LOG_TYPE_FAULT 17
#define LIMIT LMT
static unsigned criticalMessages,recorded;
static void recordEvidence(unsigned type,const char *text,bool reserved){
 assert(type==17&&text&&reserved);++recorded;
}
ACTUAL
int main(void){
 /* The separate normal log budget can already be exhausted. */
 for(unsigned i=0;i<LIMIT*2;++i)recordCritical("literal %{public}s %@ %lld");
 assert(recorded==LIMIT && criticalMessages==LIMIT*2);
 printf("Poster critical diagnostics: reserved %u-message budget survives normal startup exhaustion PASS\n",LIMIT);
}
'''.replace('LMT', str(limit))
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            (path / 'critical.c').write_text(harness.replace('ACTUAL', source[start:end]))
            subprocess.run([os.environ.get('HOST_CC', 'cc'), '-std=c11', '-Wall', '-Wextra',
                            '-Werror', '-fsanitize=address,undefined', str(path / 'critical.c'),
                            '-o', str(path / 'critical')], check=True)
            subprocess.run([str(path / 'critical')], check=True, timeout=15)

    def test_cache_scope_and_unknown_settings(self):
        jobs = {key: {'ProgramArguments': ['/Applications/' +
                                     ('PosterBoard' if 'PosterBoard' in key else 'PaperBoard') + '.app/main']}
                for key in PREPARE['POSTER_JOBS']}
        jobs['/System/Library/LaunchDaemons/unchanged.plist'] = {'RunAtLoad': True}
        original = {'VersionNumber': 7, 'LaunchDaemons': jobs, 'AppExtensions': {'keep': 1}}
        before = copy.deepcopy(original)
        data, changed = PREPARE['update_cache'](plistlib.dumps(original))
        updated = plistlib.loads(data)
        self.assertEqual(original, before)
        self.assertEqual(set(changed), PREPARE['POSTER_JOBS'])
        self.assertEqual(updated['LaunchDaemons']['/System/Library/LaunchDaemons/unchanged.plist'],
                         before['LaunchDaemons']['/System/Library/LaunchDaemons/unchanged.plist'])
        self.assertEqual(updated['AppExtensions'], before['AppExtensions'])
        self.assertEqual(PREPARE['update_cache'](data)[1], [])
        key = sorted(PREPARE['POSTER_JOBS'])[0]
        original['LaunchDaemons'][key]['EnvironmentVariables'] = {'DYLD_INSERT_LIBRARIES': '/unknown.dylib'}
        with self.assertRaises(ValueError):
            PREPARE['update_cache'](plistlib.dumps(original))
        original = before
        del original['LaunchDaemons'][key]
        with self.assertRaises(ValueError):
            PREPARE['update_cache'](plistlib.dumps(original))

    def test_built_signed_asset_receipt_and_roundtrip(self):
        source = (ROOT / 'devices/mediatek/xiaomi-pearl/xnu/source/libkern/yukino/pearl_wallpaper_media.inc').read_text()
        include_sha = hashlib.sha256(source.encode()).hexdigest()
        work = None
        for receipt_path in sorted((ROOT / 'out/pearl').rglob('verification.json'),
                                   key=lambda path: path.stat().st_mtime, reverse=True):
            try:
                candidate = json.loads(receipt_path.read_text())
            except (OSError, ValueError):
                continue
            if (candidate.get('candidate') == 'live61' and
                    candidate.get('include_sha256') == include_sha and
                    (receipt_path.parent / 'libpearl-wallpaper-live61.dylib').is_file()):
                work, receipt = receipt_path.parent, candidate
                break
        self.assertIsNotNone(work, 'no wallpaper build receipt matches the generated include')
        binary = (work / 'libpearl-wallpaper-live61.dylib').read_bytes()
        self.assertEqual(hashlib.sha256(binary).hexdigest(), receipt['sha256'])
        self.assertEqual(PREPARE['decode_include'](source, 'wallpaper_media_binary'), binary)
        for name, key in [('wallpaper_media_cache_original', 'cache_original_sha256'),
                          ('wallpaper_media_cache_fallback', 'cache_fallback_sha256'),
                          ('wallpaper_media_cache_update', 'cache_updated_sha256')]:
            self.assertEqual(hashlib.sha256(PREPARE['decode_include'](source, name)).hexdigest(), receipt[key])
        self.assertEqual(hashlib.sha256(source.encode()).hexdigest(), receipt['include_sha256'])
        self.assertEqual(PREPARE['interpose_bytes'](binary), 80)
        self.assertEqual(receipt['interpose_entries'], 5)
        self.assertTrue(receipt['signature']['code_signatures'][0]['verified_code_pages'])
        self.assertFalse(receipt['suppresses_assertions_or_exceptions'])
        for path, digest in receipt['sources'].items():
            self.assertEqual(hashlib.sha256((ROOT / path).read_bytes()).hexdigest(), digest)
        policy = (ROOT / 'application/include/lk/pearl_dyld_policy.h').read_text()
        self.assertIn(receipt['library'], policy)

    def test_actual_installer_requires_library_before_cache(self):
        source = (ROOT / 'application/gpu/pearl_gpu_install.c').read_text()
        start = source.index('static void install_wallpaper_media(void)')
        end = source.index('\n}\n', start) + 3
        body = source[start:end]
        harness = r'''
#include <assert.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <lk/pearl_gpu_assets.h>
#define Z_WAITOK 1
#define PEARL_WALLPAPER_MEDIA_FALLBACK 1
static const struct pearl_gpu_asset wallpaper_media_binary={"/usr/lib/pearl/test.dylib",NULL,0,8,0755};
static const struct pearl_gpu_asset wallpaper_media_cache_original={"original",NULL,0,0,0644};
static const struct pearl_gpu_asset wallpaper_media_cache_fallback={"fallback",NULL,0,0,0644};
static const struct pearl_gpu_asset wallpaper_media_cache_update={"updated",NULL,0,0,0644};
static int directory_error,allocation_fail,decode_error,install_error,force_error,primary_error,fallback_error;
static unsigned allocations,frees,installs,forces,caches;static int result;
static int ensure_directory_path(const char *p){assert(!strcmp(p,"/usr/lib/pearl"));return directory_error;}
static void *kalloc_data(unsigned n,int flags){assert(n==8&&flags==1);++allocations;return allocation_fail?NULL:malloc(n);}
static void kfree_data(void *p,unsigned n){assert(n==8&&p);++frees;free(p);}
static int decode_asset(const struct pearl_gpu_asset *a,unsigned char *p){assert(a==&wallpaper_media_binary&&p);return decode_error;}
static int install_file(const struct pearl_gpu_asset *a,const unsigned char *p){assert(a==&wallpaper_media_binary&&p);++installs;return install_error;}
static int force_write_file(const struct pearl_gpu_asset *a,const unsigned char *p){assert(a==&wallpaper_media_binary&&p);++forces;return force_error;}
static int activate_cache(const struct pearl_gpu_asset *a,const struct pearl_gpu_asset *b){
 assert(b==&wallpaper_media_cache_update);++caches;
 assert(a==&wallpaper_media_cache_original || a==&wallpaper_media_cache_fallback);
 return a==&wallpaper_media_cache_original?primary_error:fallback_error;
}
static int quiet_log(const char *format,...){
 (void)format;va_list a;va_start(a,format);
 const char *path=va_arg(a,const char *);assert(path==wallpaper_media_binary.path);
 result=va_arg(a,int);va_end(a);return 0;
}
#define printf quiet_log
ACTUAL
#undef printf
static void reset(void){directory_error=allocation_fail=decode_error=install_error=force_error=primary_error=fallback_error=0;allocations=frees=installs=forces=caches=0;result=-1;}
int main(void){
 reset();install_wallpaper_media();assert(!result&&installs==1&&!forces&&caches==1&&frees==1);
 reset();install_error=EEXIST;install_wallpaper_media();assert(!result&&installs==1&&forces==1&&caches==1&&frees==1);
 reset();install_error=EEXIST;force_error=EIO;install_wallpaper_media();assert(result==EIO&&installs==1&&forces==1&&!caches&&frees==1);
 reset();primary_error=EEXIST;install_wallpaper_media();assert(!result&&caches==2&&frees==1);
 reset();primary_error=EEXIST;fallback_error=EEXIST;install_wallpaper_media();assert(result==EEXIST&&caches==2);
 reset();primary_error=EIO;install_wallpaper_media();assert(result==EIO&&caches==1);
 reset();directory_error=EEXIST;install_wallpaper_media();assert(result==EEXIST&&!allocations&&!caches&&!forces);
 reset();allocation_fail=1;install_wallpaper_media();assert(result==ENOMEM&&!installs&&!caches&&!frees&&!forces);
 reset();decode_error=EIO;install_wallpaper_media();assert(result==EIO&&!installs&&!caches&&frees==1&&!forces);
 puts("Wallpaper installer: verified library before cache, exact replacement before activation, failures preserve cache PASS");
}
'''
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            (path / 'install.c').write_text(harness.replace('ACTUAL', body))
            subprocess.run([os.environ.get('HOST_CC', 'cc'), '-std=c11', '-Wall', '-Wextra',
                            '-Werror', '-g', '-fsanitize=address,undefined',
                            '-I' + str(ROOT / 'application/include'), str(path / 'install.c'),
                            '-o', str(path / 'install')], check=True)
            subprocess.run([str(path / 'install')], check=True, timeout=15)


if __name__ == '__main__':
    unittest.main()
