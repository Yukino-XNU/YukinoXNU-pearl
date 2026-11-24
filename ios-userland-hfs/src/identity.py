#!/usr/bin/env python3
"""Validate the firmware manifest and derive a stable local GUI identity.

This module deliberately contains no kernel policy or Apple trust logic.  It
only checks that the extracted BuildManifest and DeviceTree match the selected
firmware pin, and derives the same kind of local development UUID used for
per-host preferences.
"""
import hashlib
import plistlib
import struct
import uuid
from pathlib import Path


def _selected_identity(manifest, pin):
    data = plistlib.loads(Path(manifest).read_bytes())
    if (data.get('ProductBuildVersion') != pin['build'] or
            data.get('ProductVersion') != pin['version'] or
            pin['product'] not in data.get('SupportedProductTypes', [])):
        raise ValueError('firmware manifest does not match config/source.json')
    candidates = [item for item in data.get('BuildIdentities', [])
                  if item.get('Info', {}).get('DeviceClass', '').lower() ==
                  pin['board'].lower()]
    if not candidates:
        raise ValueError('selected board has no build identity')
    return data, candidates[0]


def verify(manifest, pin):
    """Check manifest/DeviceTree and return the BuildManifest SHA-384.

    The digest is informative metadata.  It is not an Apple signature or a
    boot-trust assertion.
    """
    manifest = Path(manifest)
    data, selected = _selected_identity(manifest, pin)
    expected = selected.get('Manifest', {}).get('DeviceTree', {}).get('Digest')
    device_tree = manifest.parent / 'DeviceTree.im4p'
    if not expected or not device_tree.is_file():
        raise ValueError('extracted DeviceTree is missing')
    raw = device_tree.read_bytes()
    kind = {20: 'sha1', 32: 'sha256', 48: 'sha384'}.get(len(expected))
    if not kind or hashlib.new(kind, raw).digest() != expected:
        raise ValueError('DeviceTree digest differs from BuildManifest')
    return hashlib.sha384(manifest.read_bytes()).hexdigest().upper()


def identity_values(manifest, pin):
    data, selected = _selected_identity(manifest, pin)
    digest = hashlib.sha384(Path(manifest).read_bytes()).digest()
    chip = int(str(selected['ApChipID']), 0)
    if not 0 < chip <= 0xffffffff:
        raise ValueError('invalid firmware chip ID')
    local_id = int.from_bytes(
        hashlib.sha256(b'ios-userland-builder development ' +
                       Path(manifest).read_bytes()).digest()[:8], 'little')
    return digest, chip, local_id


def platform_uuid(manifest, pin):
    """Derive a stable local host UUID (not an Apple device identity)."""
    _, chip, local_id = identity_values(manifest, pin)
    namespace = bytes.fromhex('a6dd4ccbb5e84af5acddb6dc6a0542b8')
    data = namespace + struct.pack('<QI', local_id, chip)
    return str(uuid.UUID(bytes=hashlib.sha1(data).digest()[:16],
                         version=5)).upper()
