#!/usr/bin/env python3
"""Generate the finite CommCenter override restored before original launchd.

Stock iOS 16.7 launchd reads this root-owned flat label/boolean dictionary.
The original launchd executable, service cache and service plists stay intact.
This generator does not establish that a hardware boot used the override.
"""
import copy
import hashlib
import os
from pathlib import Path
import plistlib
import stat
import tempfile

ROOT = Path(__file__).resolve().parents[2]
OUTPUT_ROOT = ROOT / 'out'
POLICY_PATH = 'private/var/db/com.apple.xpc.launchd/disabled.plist'
COMMCENTER_LABELS = (
    'com.apple.CommCenter',
    'com.apple.CommCenterMobileHelper',
    'com.apple.CommCenterRootHelper',
)
MAX_BYTES = 64 << 10
MAX_ENTRIES = 1024
STAMP_NS = 1777507200 * 10**9


def merge_disabled_state(existing):
    """Return a new dictionary preserving valid unrelated disabled state."""
    if type(existing) is not dict or len(existing) > MAX_ENTRIES:
        raise ValueError('disabled state must be a bounded dictionary')
    for label, value in existing.items():
        if (type(label) is not str or not label or len(label.encode('utf-8')) > 255 or
                any(ord(c) < 32 or ord(c) == 127 or c in '/\\' for c in label)):
            raise ValueError('invalid disabled service label')
        if type(value) is not bool and not (
                type(value) is dict and type(value.get('Disabled')) is bool):
            raise ValueError('disabled service state must be boolean or legacy Disabled dictionary')
    merged = copy.deepcopy(existing)
    merged.update({label: True for label in COMMCENTER_LABELS})
    if len(merged) > MAX_ENTRIES:
        raise ValueError('disabled state has too many entries')
    try:
        encoded = plistlib.dumps(merged, fmt=plistlib.FMT_XML, sort_keys=True)
    except (TypeError, ValueError, OverflowError, RecursionError) as error:
        raise ValueError('invalid disabled-state plist values') from error
    if len(encoded) > MAX_BYTES:
        raise ValueError('disabled-state plist exceeds the fixed size limit')
    return merged


def _existing_state(nodes):
    row = nodes.get(POLICY_PATH)
    if row is None:
        return {}
    if (type(row) is not dict or row.get('path') != POLICY_PATH or type(row.get('mode')) is not int or
            not stat.S_ISREG(row.get('mode', 0)) or row.get('uid') != 0 or
            row['mode'] & 0o022 or type(row.get('size')) is not int or
            not 0 <= row['size'] <= MAX_BYTES or type(row.get('source_file')) is not str):
        raise ValueError('existing disabled state has unsafe type, ownership or size')
    source = Path(row['source_file'])
    if (source.is_symlink() or not source.resolve().is_relative_to(OUTPUT_ROOT.resolve()) or
            not stat.S_ISREG(source.stat().st_mode) or source.stat().st_size != row['size']):
        raise ValueError('existing disabled-state source must be a bounded local regular file')
    with source.open('rb') as input_file:
        if os.fstat(input_file.fileno()).st_size != row['size']:
            raise ValueError('existing disabled-state source changed size')
        data = input_file.read(MAX_BYTES + 1)
    if len(data) != row['size'] or len(data) > MAX_BYTES:
        raise ValueError('existing disabled-state source changed or exceeds the size limit')
    if hashlib.sha256(data).hexdigest() != row.get('sha256'):
        raise ValueError('existing disabled-state bytes differ from their manifest')
    try:
        return plistlib.loads(data)
    except (ValueError, plistlib.InvalidFileException) as error:
        raise ValueError('existing disabled-state plist is malformed') from error


def apply_commcenter_boot_policy(nodes, work, *, stamp_ns=STAMP_NS):
    """Add only the override and fixed root directory metadata to image nodes."""
    if type(nodes) is not dict or type(stamp_ns) is not int or not 0 <= stamp_ns < 2**63:
        raise ValueError('invalid node dictionary or timestamp')
    work = Path(work)
    if (work.is_symlink() or not work.resolve().is_relative_to((ROOT / 'out/pearl').resolve()) or
            (work / 'ios-20H392.apfs').exists()):
        raise ValueError('policy generation requires a fresh Pearl workspace before formatting')
    updates = {}
    parts = POLICY_PATH.split('/')[:-1]
    for length in range(1, len(parts) + 1):
        name = '/'.join(parts[:length])
        row = nodes.get(name)
        if row is not None and (type(row) is not dict or row.get('path') != name or
                                type(row.get('mode')) is not int or
                                not stat.S_ISDIR(row.get('mode', 0))):
            raise ValueError('policy path crosses a file or symlink: ' + name)
        updates[name] = {**(row or {}), 'path': name, 'mode': stat.S_IFDIR | 0o755,
                         'uid': 0, 'gid': 0, 'mtime_ns': stamp_ns,
                         'size': 0, 'link': '', 'bsd_flags': 0, 'xattrs': []}
    existing = _existing_state(nodes)
    merged = merge_disabled_state(existing)
    data = plistlib.dumps(merged, fmt=plistlib.FMT_XML, sort_keys=True)
    generated = work / 'generated'
    if generated.is_symlink():
        raise ValueError('generated policy directory must not be a symlink')
    generated.mkdir(parents=True, exist_ok=True)
    destination = generated / 'launchd-commcenter-disabled.plist'
    temporary = None
    try:
        with tempfile.NamedTemporaryFile(dir=generated, prefix='.commcenter-', delete=False) as output:
            temporary = Path(output.name)
            output.write(data)
        os.replace(temporary, destination)
    finally:
        if temporary is not None and temporary.exists():
            temporary.unlink()
    digest = hashlib.sha256(data).hexdigest()
    updates[POLICY_PATH] = {'path': POLICY_PATH, 'mode': stat.S_IFREG | 0o644,
        'uid': 0, 'gid': 0, 'mtime_ns': stamp_ns, 'size': len(data),
        'sha256': digest, 'source_file': str(destination.resolve()), 'plain': False,
        'link': '', 'bsd_flags': 0, 'xattrs': []}
    nodes.update(updates)
    return {'disabled_labels': list(COMMCENTER_LABELS),
            'override_path': '/' + POLICY_PATH, 'sha256': digest, 'bytes': len(data),
            'preserved_other_state_entries': len(set(existing) - set(COMMCENTER_LABELS)),
            'original_launchd_and_service_cache_modified': False,
            'hardware_runtime_verified': False}
