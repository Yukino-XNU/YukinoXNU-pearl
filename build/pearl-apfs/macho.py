"""Bounded signature verification for the locally built ARM64 executables."""
import hashlib
import struct


def verify(path):
    data = path.read_bytes()
    if len(data) < 32:
        raise ValueError('truncated Mach-O')
    magic, cpu, subtype, kind, count, command_bytes = struct.unpack_from('<6I', data)
    if (magic, cpu, subtype, kind) != (0xfeedfacf, 0x100000c, 0, 2):
        raise ValueError('plain ARM64 executable required')
    if command_bytes > len(data) - 32:
        raise ValueError('invalid load command size')
    at, signatures, platforms, dependencies = 32, [], [], []
    for _ in range(count):
        command, size = struct.unpack_from('<II', data, at)
        if size < 8 or size % 8 or at + size > 32 + command_bytes:
            raise ValueError('invalid load command')
        if command == 0x1d:
            signatures.append(struct.unpack_from('<II', data, at + 8))
        elif command == 0x32:
            platforms.append(struct.unpack_from('<III', data, at + 8))
        elif command == 0x2c and struct.unpack_from('<I', data, at + 16)[0]:
            raise ValueError('unexpected encrypted executable')
        elif command in (0xc, 0x80000018):
            offset = struct.unpack_from('<I', data, at + 8)[0]
            if not 24 <= offset < size:
                raise ValueError('invalid dependency name')
            dependencies.append(data[at + offset:at + size].split(b'\0', 1)[0].decode())
        at += size
    if at != 32 + command_bytes or len(signatures) != 1 or len(platforms) != 1 or platforms[0][:2] != (2, 0x100000):
        raise ValueError('iOS 16.0 executable/signature required')
    offset, size = signatures[0]
    if size < 12 or offset + size > len(data):
        raise ValueError('invalid signature range')
    signature = data[offset:offset + size]
    magic, total, slots = struct.unpack_from('>III', signature)
    if magic != 0xfade0cc0 or total > size or 12 + 8 * slots > total:
        raise ValueError('invalid signature superblob')
    code_directories = []
    for index in range(slots):
        slot, start = struct.unpack_from('>II', signature, 12 + 8 * index)
        if start + 8 > total:
            raise ValueError('invalid signature slot')
        magic, length = struct.unpack_from('>II', signature, start)
        if length < 8 or start + length > total:
            raise ValueError('invalid signature blob')
        if magic != 0xfade0c02 or not (slot == 0 or 0x1000 <= slot <= 0x1005):
            continue
        cd = signature[start:start + length]
        if len(cd) < 44 or cd[36:38] != bytes((32, 2)):
            continue
        hash_offset, _, specials, pages, limit = struct.unpack_from('>IIIII', cd, 16)
        page_bytes = 1 << cd[39]
        if not 4096 <= page_bytes <= 65536 or limit != offset or pages != (limit + page_bytes - 1) // page_bytes:
            raise ValueError('unexpected CodeDirectory coverage')
        if hash_offset < specials * 32 or hash_offset + pages * 32 > len(cd):
            raise ValueError('invalid CodeDirectory hashes')
        for page in range(pages):
            digest = hashlib.sha256(data[page * page_bytes:min((page + 1) * page_bytes, limit)]).digest()
            if digest != cd[hash_offset + page * 32:hash_offset + (page + 1) * 32]:
                raise ValueError('native code page signature mismatch')
        code_directories.append({'cdhash': hashlib.sha256(cd).digest()[:20].hex(),
                                 'verified_code_pages': pages, 'page_bytes': page_bytes})
    if not code_directories:
        raise ValueError('native SHA256 CodeDirectory required')
    return {'architecture': 'arm64', 'file_type': 'MH_EXECUTE', 'platform': 'iOS',
            'minimum_os': '16.0', 'sdk_version_raw': platforms[0][2],
            'dependencies': dependencies, 'code_signatures': code_directories}
