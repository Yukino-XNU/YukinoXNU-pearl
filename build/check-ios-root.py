#!/usr/bin/env python3
"""Read-only preflight for a pinned journaled iOS development root image."""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import plistlib
import stat
import struct
import subprocess

ROOT = Path(__file__).resolve().parent.parent
TOOL = ROOT/'build/tools/ios-root/bin/hfs-read'


def check(image, gui=False, migration=False, desktop=False, camera=False, bootstrap=False):
    pin = json.loads((ROOT/'ipsw/source.json').read_text())
    manifest = ROOT/'ipsw/extracted'/pin['build']/'BuildManifest.plist'
    boot_hash = hashlib.sha384(manifest.read_bytes()).hexdigest().upper()
    initial = image.stat()
    with image.open('rb') as stream:
        stream.seek(1024)
        header = stream.read(512)
    if (header[:2] != b'HX' or not struct.unpack_from('>I', header, 4)[0] & 0x2000 or
            not struct.unpack_from('>I', header, 12)[0]):
        raise ValueError('journaled HFSX root required')
    checked = []
    def read(name, head=None):
        args = [str(TOOL), str(image), name]
        if head is not None:
            args.append(str(head))
        return subprocess.check_output(args)
    def metadata(name, mode=None, owner=None):
        value = json.loads(subprocess.check_output([str(TOOL), str(image), name, '--stat']))
        if mode is not None and value['mode'] != mode:
            raise ValueError('incorrect file type/permissions: '+name)
        if owner is not None and (value['uid'], value['gid']) != owner:
            raise ValueError('incorrect ownership: '+name)
        checked.append(name)
        return value

    def arm64_executable(name):
        item = metadata(name)
        if (not stat.S_ISREG(item['mode']) or not item['mode'] & 0o111 or
                read(name, 8) != struct.pack('<II', 0xfeedfacf, 0x100000c)):
            raise ValueError('native ARM64 executable missing: '+name)

    def app(bundle, identifier, executable):
        info = bundle+'/Info.plist'
        metadata(info)
        plist = plistlib.loads(read(info))
        if plist.get('CFBundleIdentifier') != identifier or plist.get('CFBundleExecutable') != executable:
            raise ValueError('unexpected application identity: '+bundle)
        arm64_executable(bundle+'/'+executable)

    bag = '/private/var/keybags/systembag.kb'
    metadata('/private/var/keybags', stat.S_IFDIR | 0o700, (0, 0))
    metadata(bag, stat.S_IFREG | 0o600, (0, 0))
    if plistlib.loads(read(bag)).get('KeyBagKeys') != b'YukinoXNU unprotected test bag':
        raise ValueError('missing no-crypto development keybag')
    version = plistlib.loads(read('/System/Library/CoreServices/SystemVersion.plist'))
    if version['ProductBuildVersion'] != pin['build'] or version['ProductVersion'] != pin['version']:
        raise ValueError('root userland version differs from firmware pin')
    for name in ('/sbin/launchd', '/usr/lib/dyld'):
        arm64_executable(name)
    metadata('/private/preboot/'+boot_hash+'/usr/standalone/firmware', stat.S_IFDIR | 0o755, (0, 0))
    base = '/System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64'
    # The pinned userland requires the main cache and these 42 subcaches.
    suffixes = [''] + ['.%02d' % n for n in range(1, 27)]
    suffixes += ['.27.dylddata', '.28.dyldlinkedit']
    suffixes += ['.%02d' % n for n in range(29, 41)] + ['.41.dylddata', '.42.dyldlinkedit']
    for suffix in suffixes:
        name = base+suffix
        metadata(name)
        if not read(name, 16).startswith(b'dyld_v1'):
            raise ValueError('invalid shared cache part: '+name)
    if gui:
        migration_path = '/private/var/mobile/Library/Preferences/com.apple.migration.plist'
        metadata(migration_path, stat.S_IFREG | 0o600, (501, 501))
        if plistlib.loads(read(migration_path)).get('LastSystemVersion') != pin['build']:
            raise ValueError('GUI migration state differs from userland')
        metadata('/private/var/containers/Bundle', stat.S_IFDIR | 0o755, (33, 33))
    if migration:
        spec=importlib.util.spec_from_file_location('ios_identity',ROOT/'build/ios-identity.py')
        identity=importlib.util.module_from_spec(spec);spec.loader.exec_module(identity)
        host_uuid=identity.platform_uuid(manifest,pin)
        prefs='/private/var/mobile/Library/Preferences'
        metadata(prefs+'/ByHost',stat.S_IFDIR | 0o755,(501,501))
        for suffix in ['', '/ByHost']:
            names=['com.apple.migration.plist'] if not suffix else [
                'com.apple.migration.'+value+'.plist' for value in (host_uuid,host_uuid.lower())]
            for name in names:
                path=prefs+suffix+'/'+name
                metadata(path,stat.S_IFREG | 0o600,(501,501))
                data=plistlib.loads(read(path))
                if(data.get('LastSystemVersion')!=pin['build'] or
                   data.get('DMUserDataDisposition')!={'SyntheticDidUpgrade':False,'buildVersion':pin['build']}):
                    raise ValueError('missing same-build migration completion state: '+path)
    if desktop:
        spec=importlib.util.spec_from_file_location('ios_root',ROOT/'build/prepare-ios-root.py')
        ios=importlib.util.module_from_spec(spec);spec.loader.exec_module(ios)
        nodes={};ios.desktop_state(nodes,ROOT/'out/ios-root/desktop-check')
        for name,item in nodes.items():
            metadata(name,stat.S_IFREG | 0o600,(501,501))
            if plistlib.loads(read(name))!=plistlib.loads(Path(item[5]).read_bytes()):
                raise ValueError('incorrect development Setup state: '+name)
    if camera:
        app('/Applications/Camera.app', 'com.apple.camera', 'Camera')
        app('/Applications/MobileSlideShow.app', 'com.apple.mobileslideshow', 'MobileSlideShow')
        for framework in ('CameraUI', 'AVFCapture', 'PhotoLibraryServices'):
            path = '/System/Library/PrivateFrameworks/'+framework+'.framework/Info.plist'
            metadata(path)
        for name in ('applecamerad', 'mediaserverd'):
            label = 'com.apple.'+name
            path = '/System/Library/LaunchDaemons/'+label+'.plist'
            metadata(path)
            if plistlib.loads(read(path)).get('Label') != label:
                raise ValueError('unexpected camera launch job: '+path)
            arm64_executable('/usr/sbin/'+name)
    if bootstrap:
        prefix = '/private/var/jb'
        metadata(prefix, stat.S_IFDIR | 0o755, (0, 0))
        if gui:
            metadata('/private/var/containers/Bundle/Application', stat.S_IFDIR | 0o755, (33, 33))
        app('/Applications/Sileo.app', 'org.coolstar.SileoStore', 'Sileo')
        app(prefix+'/Applications/Sileo.app', 'org.coolstar.SileoStore', 'Sileo')
        for name in ('bash', 'apt-get', 'dpkg', 'uicache'):
            arm64_executable(prefix+'/usr/bin/'+name)
        status = prefix+'/Library/dpkg/status'
        metadata(status)
        if not read(status, 4096).startswith(b'Package: '):
            raise ValueError('missing Procursus package database')
    final = image.stat()
    if (initial.st_size, initial.st_mtime_ns) != (final.st_size, final.st_mtime_ns):
        raise ValueError('image changed during read-only preflight')
    return {'passed': True, 'read_only': True, 'image': str(image.resolve()),
            'bytes': initial.st_size, 'build': pin['build'], 'gui_restore_state': gui,
            'migration_state_prepared': migration,
            'development_desktop_state': desktop,
            'camera_components_verified': camera,
            'procursus_components_verified': bootstrap,
            'checked_paths': checked, 'hardware_tested': False}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('image', type=Path)
    parser.add_argument('--gui', action='store_true')
    parser.add_argument('--migration-ready', action='store_true')
    parser.add_argument('--desktop', action='store_true')
    parser.add_argument('--camera', action='store_true', help='verify Camera, Photos and the capture service files')
    parser.add_argument('--bootstrap', action='store_true', help='verify the Procursus prefix and Sileo app')
    parser.add_argument('--report', type=Path)
    args = parser.parse_args()
    report = check(args.image, args.gui, args.migration_ready, args.desktop, args.camera, args.bootstrap)
    if args.report:
        if args.report.resolve() == args.image.resolve():
            parser.error('report must differ from image')
        args.report.parent.mkdir(parents=True, exist_ok=True)
        args.report.write_text(json.dumps(report, indent=2)+'\n')
    print('Read-only iOS root preflight passed: '+str(args.image))


if __name__ == '__main__':
    main()
