/* SPDX-License-Identifier: MIT */
/* Install through mounted XNU VFS before launchd reads jobs. Refuse different
 * assets; exchange only the exact captured cache after retaining its backup. */
struct nameidata;
#include <libkern/libkern.h>
#include <libkern/zlib.h>
#include <kern/kalloc.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/proc.h>
#include <sys/vm.h>
#include <sys/mount.h>
#include <sys/vnode.h>
#include <sys/vnode_if.h>
#include <sys/uio.h>
#include <lk/pearl_gpu_assets.h>

__attribute__((weak)) unsigned pearl_gpu_bundle(const struct pearl_gpu_asset **assets)
{
    *assets = NULL;
    return 0;
}

/* A self-contained SHA-256: this kernel has no CRYPTO_SHA2 provider, and the
 * one root upgrade this installer performs is identified by its digest. */
struct pearl_sha256 {
    uint32_t state[8];
    uint64_t bytes;
    unsigned char block[64];
    unsigned used;
};
static const uint32_t pearl_sha256_k[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
};
static uint32_t pearl_sha256_ror(uint32_t x, unsigned n)
{
    return (x >> n) | (x << (32 - n));
}
static void pearl_sha256_block(struct pearl_sha256 *s, const unsigned char *p)
{
    uint32_t w[64], a, b, c, d, e, f, g, h;
    unsigned i;
    for (i = 0; i < 16; ++i)
        w[i] = ((uint32_t)p[4*i] << 24) | ((uint32_t)p[4*i+1] << 16) |
               ((uint32_t)p[4*i+2] << 8) | (uint32_t)p[4*i+3];
    for (i = 16; i < 64; ++i) {
        uint32_t s0 = pearl_sha256_ror(w[i-15], 7) ^ pearl_sha256_ror(w[i-15], 18) ^ (w[i-15] >> 3);
        uint32_t s1 = pearl_sha256_ror(w[i-2], 17) ^ pearl_sha256_ror(w[i-2], 19) ^ (w[i-2] >> 10);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    a = s->state[0]; b = s->state[1]; c = s->state[2]; d = s->state[3];
    e = s->state[4]; f = s->state[5]; g = s->state[6]; h = s->state[7];
    for (i = 0; i < 64; ++i) {
        uint32_t t1 = h + (pearl_sha256_ror(e, 6) ^ pearl_sha256_ror(e, 11) ^ pearl_sha256_ror(e, 25)) +
                      ((e & f) ^ (~e & g)) + pearl_sha256_k[i] + w[i];
        uint32_t t2 = (pearl_sha256_ror(a, 2) ^ pearl_sha256_ror(a, 13) ^ pearl_sha256_ror(a, 22)) +
                      ((a & b) ^ (a & c) ^ (b & c));
        h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    s->state[0] += a; s->state[1] += b; s->state[2] += c; s->state[3] += d;
    s->state[4] += e; s->state[5] += f; s->state[6] += g; s->state[7] += h;
}
static void pearl_sha256_init(struct pearl_sha256 *s)
{
    static const uint32_t seed[8] = {
        0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
        0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19
    };
    memcpy(s->state, seed, sizeof(seed));
    s->bytes = 0;
    s->used = 0;
}
static void pearl_sha256_update(struct pearl_sha256 *s, const void *data, size_t length)
{
    const unsigned char *p = (const unsigned char *)data;
    s->bytes += length;
    while (length) {
        unsigned n = 64 - s->used;
        if (n > length) n = (unsigned)length;
        memcpy(s->block + s->used, p, n);
        s->used += n; p += n; length -= n;
        if (s->used == 64) {
            pearl_sha256_block(s, s->block);
            s->used = 0;
        }
    }
}
static void pearl_sha256_final(struct pearl_sha256 *s, unsigned char out[32])
{
    uint64_t bits = s->bytes * 8;
    unsigned i;
    s->block[s->used++] = 0x80;
    if (s->used > 56) {
        memset(s->block + s->used, 0, 64 - s->used);
        pearl_sha256_block(s, s->block);
        s->used = 0;
    }
    memset(s->block + s->used, 0, 56 - s->used);
    for (i = 0; i < 8; ++i) s->block[63 - i] = (unsigned char)(bits >> (8 * i));
    pearl_sha256_block(s, s->block);
    for (i = 0; i < 8; ++i) {
        out[4*i] = (unsigned char)(s->state[i] >> 24);
        out[4*i+1] = (unsigned char)(s->state[i] >> 16);
        out[4*i+2] = (unsigned char)(s->state[i] >> 8);
        out[4*i+3] = (unsigned char)s->state[i];
    }
}
static int pearl_sha256_file(vnode_t vp, uint64_t size, unsigned char out[32])
{
    struct pearl_sha256 sha;
    vfs_context_t ctx = vfs_context_current();
    unsigned char *buffer = (unsigned char *)kalloc_data(65536, Z_WAITOK);
    int error = buffer ? 0 : ENOMEM;
    uint64_t off;
    pearl_sha256_init(&sha);
    for (off = 0; !error && off < size; ) {
        unsigned n = (size - off) > 65536 ? 65536 : (unsigned)(size - off);
        int resid = 0;
        error = vn_rdwr(UIO_READ, vp, (caddr_t)buffer, n, (off_t)off, UIO_SYSSPACE, IO_NOAUTH,
                        vfs_context_ucred(ctx), &resid, current_proc());
        if (!error && resid) error = EIO;
        if (!error) pearl_sha256_update(&sha, buffer, n);
        off += n;
    }
    if (buffer) kfree_data(buffer, 65536);
    if (!error) pearl_sha256_final(&sha, out);
    return error;
}

/* The root registrar this build replaces. Its bytes are not carried again: the
 * digest identifies the exact signed program on the Data volume. */
#define PEARL_PREVIOUS_ROOT_BYTES 16705568ULL
static const unsigned char pearl_previous_root_sha256[32] = {
    0x7e, 0xa9, 0xd4, 0xfd, 0x81, 0x67, 0x17, 0x90, 0xfd, 0x94, 0x2f, 0xa5, 0x90, 0x41, 0xfe, 0x18,
    0x47, 0x0f, 0x30, 0x32, 0x26, 0x9c, 0x52, 0x31, 0x75, 0x8a, 0x33, 0x6b, 0xe1, 0x27, 0x11, 0xbe
};
#define PEARL_PREVIOUS_PANVK_BYTES 16181968U
static const unsigned char pearl_previous_panvk_sha256[32] = {
    0xfe, 0x11, 0xe2, 0xf0, 0xd5, 0x98, 0x51, 0x44, 0x71, 0x97, 0xd3, 0xcf, 0x5a, 0xf3, 0x0b, 0x96,
    0x0f, 0xbc, 0x30, 0x17, 0x8a, 0x66, 0xe4, 0x1c, 0x86, 0x2d, 0x83, 0x5e, 0x17, 0xd3, 0x53, 0x8a
};
#define PEARL_CAPTURED_ROOT_BYTES 16706416ULL
static const unsigned char pearl_captured_root_sha256[32] = {
    0xab, 0xf8, 0x99, 0x11, 0xd4, 0x55, 0xa1, 0xcd, 0xbf, 0x1f, 0x3a, 0x0b, 0xf9, 0xc9, 0xfe, 0x93,
    0x86, 0x16, 0xae, 0x8c, 0xc2, 0x93, 0xfe, 0x47, 0x80, 0xf2, 0x24, 0x8f, 0x4a, 0x0c, 0x93, 0x76
};
#define PEARL_SYSAPPS_PREVIOUS_ROOT_BYTES 16706624ULL
static const unsigned char pearl_sysapps_previous_root_sha256[32] = {
    0xeb, 0x9b, 0xfc, 0x32, 0xdb, 0x04, 0xf8, 0x63, 0x5c, 0x6d, 0x6f, 0x88, 0xc4, 0x68, 0x79, 0x9a,
    0x16, 0x8f, 0x3c, 0xb7, 0xf9, 0xc6, 0x10, 0x54, 0xf4, 0xbd, 0x66, 0xa0, 0x0b, 0xc3, 0xaf, 0x97
};
#define PEARL_U12_ROOT_BYTES 16760448ULL
static const unsigned char pearl_u12_root_sha256[32] = {
    0xe8, 0xe7, 0xb5, 0xf6, 0x21, 0x56, 0xdc, 0xb2, 0xdd, 0x40, 0xe5, 0x14, 0x92, 0xf5, 0x56, 0x52,
    0xf3, 0x9a, 0x26, 0xf7, 0x3f, 0x1e, 0xa6, 0x4c, 0x92, 0x82, 0x3f, 0xc8, 0x96, 0x45, 0x48, 0x8e
};
#define PEARL_ROOT_STAGE_PATH "/usr/libexec/gpu-test.pearl-stage-v26-sysapps-owner"
static const unsigned char pearl_captured_panvk_sha256[32] = {
    0x36, 0x4b, 0x5f, 0xbb, 0x87, 0xaf, 0x77, 0xe8, 0xf9, 0xce, 0x3c, 0x75, 0xf3, 0xe0, 0x2d, 0xab,
    0x79, 0x9a, 0xd4, 0x1e, 0x63, 0xc7, 0x56, 0xc1, 0x46, 0x74, 0xcf, 0xcd, 0xf3, 0x23, 0x92, 0x48
};
static int previous_root_matches(uint64_t bytes, const unsigned char digest[32])
{
    return (bytes == PEARL_PREVIOUS_ROOT_BYTES && !memcmp(digest, pearl_previous_root_sha256, 32)) ||
           (bytes == PEARL_CAPTURED_ROOT_BYTES && !memcmp(digest, pearl_captured_root_sha256, 32)) ||
           (bytes == PEARL_SYSAPPS_PREVIOUS_ROOT_BYTES && !memcmp(digest, pearl_sysapps_previous_root_sha256, 32)) ||
           (bytes == PEARL_U12_ROOT_BYTES && !memcmp(digest, pearl_u12_root_sha256, 32));
}
static int previous_panvk_kind(const unsigned char digest[32])
{
    if (!memcmp(digest, pearl_previous_panvk_sha256, 32)) return 1;
    if (!memcmp(digest, pearl_captured_panvk_sha256, 32)) return 3;
    return 0;
}
#define PEARL_PANVK_STAGE_PATH "/usr/lib/libpearl-panvk.dylib.pearl-stage-ra4"
#define PEARL_PANVK_BACKUP_PATH "/usr/lib/libpearl-panvk.dylib.pearl-backup-ra4"
#define PEARL_PANVK_MARKER_PATH "/usr/lib/.pearl-panvk-ra4"

/* XNU zlib is built with NO_ZCFUNCS: even inflateInit needs explicit
 * callbacks. The generic uncompress() leaves them NULL in this kernel. */
static voidpf asset_zalloc(voidpf opaque, uInt items, uInt size)
{
    (void)opaque;
    if (!items || !size || items > SIZE_MAX / size) return NULL;
    size_t bytes = (size_t)items * size;
    if (bytes > 1024 * 1024) return NULL;
    size_t total = bytes + 2 * sizeof(size_t);
    size_t *header = (size_t *)kalloc_data(total, Z_WAITOK | Z_ZERO);
    if (!header) return NULL;
    header[0] = total;
    return header + 2;
}

static void asset_zfree(voidpf opaque, voidpf pointer)
{
    (void)opaque;
    if (!pointer) return;
    size_t *header = (size_t *)pointer - 2;
    kfree_data(header, header[0]);
}

static int decode_asset(const struct pearl_gpu_asset *a, unsigned char *raw)
{
    z_stream stream;
    memset(&stream, 0, sizeof(stream));
    stream.zalloc = asset_zalloc;
    stream.zfree = asset_zfree;
    stream.next_in = (Bytef *)a->compressed;
    stream.avail_in = a->compressed_bytes;
    stream.next_out = raw;
    stream.avail_out = a->raw_bytes;
    int result = inflateInit(&stream);
    if (result != Z_OK) return result == Z_MEM_ERROR ? ENOMEM : EINVAL;
    result = inflate(&stream, Z_FINISH);
    int error = result == Z_STREAM_END && stream.total_out == a->raw_bytes &&
        stream.total_in == a->compressed_bytes ? 0 : EINVAL;
    if (inflateEnd(&stream) != Z_OK) error = EINVAL;
    return error;
}

static int check_file(vnode_t vp, const unsigned char *data, unsigned bytes)
{
    vfs_context_t ctx = vfs_context_current();
    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_data_size);
    VATTR_WANTED(&va, va_uid);
    VATTR_WANTED(&va, va_mode);
    int error = vnode_getattr(vp, &va, ctx);
    if (!error && (vnode_vtype(vp) != VREG || va.va_uid != 0 ||
        (va.va_mode & 022) || va.va_data_size != bytes)) error = EEXIST;
    unsigned char *buffer = error ? NULL : kalloc_data(65536, Z_WAITOK);
    if (!error && !buffer) error = ENOMEM;
    for (unsigned off = 0; !error && off < bytes;) {
        unsigned n = bytes - off;
        if (n > 65536) n = 65536;
        int resid = 0;
        error = vn_rdwr(UIO_READ, vp, (caddr_t)buffer, n, off, UIO_SYSSPACE,
            IO_NOAUTH, vfs_context_ucred(ctx), &resid, current_proc());
        if (!error && resid) error = EIO;
        if (!error && memcmp(buffer, data + off, n)) error = EEXIST;
        off += n;
    }
    if (buffer) kfree_data(buffer, 65536);
    return error;
}

static int check_asset_file(vnode_t vp, const struct pearl_gpu_asset *a, const unsigned char *data)
{
    vfs_context_t ctx = vfs_context_current();
    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_uid);
    VATTR_WANTED(&va, va_gid);
    VATTR_WANTED(&va, va_mode);
    int error = vnode_getattr(vp, &va, ctx);
    if (!error && (va.va_uid != 0 || va.va_gid != 0 ||
        (va.va_mode & 07777) != a->mode)) error = EEXIST;
    if (!error) error = check_file(vp, data, a->raw_bytes);
    return error;
}

static int write_asset_file(vnode_t vp, const struct pearl_gpu_asset *a, const unsigned char *data)
{
    vfs_context_t ctx = vfs_context_current();
    int error = vnode_vtype(vp) == VREG ? 0 : EINVAL;
    int resid = 0;
    if (!error) error = vn_rdwr(UIO_WRITE, vp, (caddr_t)data, a->raw_bytes, 0,
        UIO_SYSSPACE, IO_NOAUTH | IO_SYNC, vfs_context_ucred(ctx), &resid, current_proc());
    if (!error && resid) error = EIO;
    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_SET(&va, va_uid, 0);
    VATTR_SET(&va, va_gid, 0);
    VATTR_SET(&va, va_mode, (mode_t)a->mode);
    if (!error) error = vnode_setattr(vp, &va, ctx);
    if (!error) error = check_asset_file(vp, a, data);
    if (!error) error = VNOP_FSYNC(vp, MNT_WAIT, ctx);
    return error;
}

static int install_file(const struct pearl_gpu_asset *a, const unsigned char *data)
{
    vfs_context_t ctx = vfs_context_current();
    vnode_t vp = NULL;
    int flags = FREAD | FWRITE | O_CREAT | O_EXCL | O_NOFOLLOW;
    int error = vnode_open(a->path, flags, a->mode, 0, &vp, ctx);
    if (error == EEXIST) {
        flags = FREAD | O_NOFOLLOW;
        error = vnode_open(a->path, flags, 0, 0, &vp, ctx);
        if (!error) error = check_asset_file(vp, a, data);
    } else if (!error) error = write_asset_file(vp, a, data);
    if (vp) {
        int close_error = vnode_close(vp, flags, ctx);
        if (!error) error = close_error;
    }
    return error;
}

/* Unlike install_file(), this must allocate a new vnode even if a matching
 * file appears at the destination. The caller retains the open vnode through
 * commit or rollback so cleanup can remove only the file it created. */
static int create_fresh_file(const struct pearl_gpu_asset *a, const unsigned char *data, vnode_t *vp)
{
    int error = vnode_open(a->path, FREAD | FWRITE | O_CREAT | O_EXCL | O_NOFOLLOW,
        a->mode, 0, vp, vfs_context_current());
    if (!error) error = write_asset_file(*vp, a, data);
    return error;
}

/* The first Metal bundle and registrar predate the installer's own upgrade
 * paths. Remove only those exact builds (size, mode and Mach-O magic), and
 * only for the one boot that asks for it, so the fresh assets install. */
static void remove_exact_file(const char *directory, const char *name, off_t bytes)
{
    char path[256];
    if (snprintf(path, sizeof(path), "%s/%s", directory, name) >= (int)sizeof(path)) return;
    vfs_context_t ctx = vfs_context_current();
    vnode_t vp = NULL, dvp = NULL;
    int error = vnode_lookup(path, 0, &vp, ctx);
    if (error) return;
    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_data_size);
    VATTR_WANTED(&va, va_uid);
    VATTR_WANTED(&va, va_mode);
    error = vnode_getattr(vp, &va, ctx);
    unsigned char magic[4] = {0};
    int resid = 0;
    if (!error && (vnode_vtype(vp) != VREG || va.va_uid != 0 ||
        (va.va_mode & 07777) != 0755 || va.va_data_size != bytes)) error = EEXIST;
    if (!error) error = vn_rdwr(UIO_READ, vp, (caddr_t)magic, sizeof(magic), 0,
        UIO_SYSSPACE, IO_NOAUTH, vfs_context_ucred(ctx), &resid, current_proc());
    if (!error && (resid || memcmp(magic, "\xcf\xfa\xed\xfe", 4))) error = EEXIST;
    if (!error) error = vnode_lookup(directory, 0, &dvp, ctx);
    if (!error) {
        struct componentname cn;
        memset(&cn, 0, sizeof(cn));
        cn.cn_nameptr = __DECONST(char *, name);
        cn.cn_namelen = (unsigned)strlen(name);
        error = VNOP_REMOVE(dvp, vp, &cn, 0, ctx);
    }
    if (dvp) vnode_put(dvp);
    vnode_put(vp);
    printf("YukinoXNU: GPU previous %s removal error=%d\n", path, error);
}

static void remove_previous_gpu_files(void)
{
    remove_exact_file("/usr/libexec", "gpu-test", 16683376);
    remove_exact_file("/System/Library/Extensions/NativeMaliMetal.bundle",
        "NativeMaliMetal", 16219600);
}

static int activate_checked_file(const char *path, const struct pearl_gpu_asset *original,
    const struct pearl_gpu_asset *updated, const unsigned char *original_digest)
{
    vfs_context_t ctx = vfs_context_current();
    vnode_t target = NULL, stage = NULL;
    unsigned char *old = original_digest ? NULL : kalloc_data(original->raw_bytes, Z_WAITOK);
    unsigned char *fresh = kalloc_data(updated->raw_bytes, Z_WAITOK);
    int error = (old || original_digest) && fresh ? 0 : ENOMEM;
    off_t target_bytes = 0;
    if (!error && old) error = decode_asset(original, old);
    if (!error) error = decode_asset(updated, fresh);
    int flags = FREAD | FWRITE | O_NOFOLLOW;
    if (!error) error = vnode_open(path, flags, 0, 0, &target, ctx);
    if (!error) {
        struct vnode_attr va;
        VATTR_INIT(&va);
        VATTR_WANTED(&va, va_mode);
        VATTR_WANTED(&va, va_uid);
        VATTR_WANTED(&va, va_gid);
        VATTR_WANTED(&va, va_data_size);
        error = vnode_getattr(target, &va, ctx);
        if (!error && (vnode_vtype(target) != VREG || va.va_uid != 0 || va.va_gid != 0 ||
            (va.va_mode & 07777) != original->mode)) error = EEXIST;
        if (!error) target_bytes = va.va_data_size;
    }
    if (!error && !check_file(target, fresh, updated->raw_bytes)) goto out; // already active
    if (!error && original_digest) {
        unsigned char digest[32];
        error = target_bytes == (off_t)original->raw_bytes ?
            pearl_sha256_file(target, original->raw_bytes, digest) : EEXIST;
        if (!error && memcmp(digest, original_digest, sizeof(digest))) error = EEXIST;
    } else if (!error) {
        error = check_file(target, old, original->raw_bytes);
    }
    if (!error) error = install_file(updated, fresh);
    if (!error) error = vnode_open(updated->path, flags, 0, 0, &stage, ctx);
    if (!error) error = check_file(stage, fresh, updated->raw_bytes);
    if (!error && vnode_mount(target) != vnode_mount(stage)) error = EXDEV;
    if (!error) error = VNOP_EXCHANGE(target, stage, 0, ctx);
    if (!error) error = VNOP_FSYNC(target, MNT_WAIT, ctx);
    if (!error) error = VNOP_FSYNC(stage, MNT_WAIT, ctx);
out:
    if (stage) { int e = vnode_close(stage, flags, ctx); if (!error) error = e; }
    if (target) { int e = vnode_close(target, flags, ctx); if (!error) error = e; }
    if (!error) {
        error = vnode_open(path, FREAD | O_NOFOLLOW, 0, 0, &target, ctx);
        if (!error) {
            error = check_file(target, fresh, updated->raw_bytes);
            int e = vnode_close(target, FREAD | O_NOFOLLOW, ctx); if (!error) error = e;
        }
    }
    if (old) kfree_data(old, original->raw_bytes);
    if (fresh) kfree_data(fresh, updated->raw_bytes);
    return error;
}

static int activate_file(const char *path, const struct pearl_gpu_asset *original,
    const struct pearl_gpu_asset *updated)
{
    return activate_checked_file(path, original, updated, NULL);
}

static int activate_cache(const struct pearl_gpu_asset *original, const struct pearl_gpu_asset *updated)
{
    return activate_file("/System/Library/xpc/launchd.plist", original, updated);
}

#if __has_include("pearl_wallpaper_update.inc")
#include "pearl_wallpaper_update.inc"

static void install_wallpaper_update(void)
{
    int error = activate_cache(&wallpaper_cache_original, &wallpaper_cache_update);
    printf("PearlWallpaper: launchd cache activation error=%d\n", error);
}
#endif

#if __has_include("pearl_wallpaper_metal.inc")
#include "pearl_wallpaper_metal.inc"

static void install_wallpaper_metal(void)
{
    int error = activate_checked_file(wallpaper_metal_original.path,
        &wallpaper_metal_original, &wallpaper_metal_update, wallpaper_metal_original_digest);
    printf("PearlWallpaper: Metal plugin activation error=%d\n", error);
}
#endif

#if __has_include("pearl_wallpaper_limits.inc")
#include "pearl_wallpaper_limits.inc"

static void install_wallpaper_limits(void)
{
    for (unsigned i = 0; i < sizeof(wallpaper_limits) / sizeof(wallpaper_limits[0]); ++i) {
        const struct pearl_gpu_asset *original = &wallpaper_limits[i][0];
        const struct pearl_gpu_asset *updated = &wallpaper_limits[i][1];
        int error = activate_file(original->path, original, updated);
        printf("PearlWallpaper: memory policy %s activation error=%d\n", original->path, error);
    }
}
#endif

#if __has_include("pearl_wallpaper_media.inc")
#include "pearl_wallpaper_media.inc"

static void install_wallpaper_media(void)
{
    unsigned char *binary = kalloc_data(wallpaper_media_binary.raw_bytes, Z_WAITOK);
    int error = binary ? decode_asset(&wallpaper_media_binary, binary) : ENOMEM;
    if (!error) error = install_file(&wallpaper_media_binary, binary);
    if (!error) error = activate_cache(&wallpaper_media_cache_original, &wallpaper_media_cache_update);
    if (binary) kfree_data(binary, wallpaper_media_binary.raw_bytes);
    printf("PearlWallpaper: mediaserverd prewarm component activation error=%d\n", error);
}
#endif

#if __has_include("pearl_statusbar_update.inc")
#include "pearl_statusbar_update.inc"

static void install_statusbar_update(void)
{
    int error = activate_file("/usr/lib/pearl/libpearl-statusbar.dylib",
        &statusbar_original, &statusbar_update);
    printf("PearlStatusBar: offset component activation error=%d\n", error);
}
#endif

static int upgrade_test(const struct pearl_gpu_asset *original, const struct pearl_gpu_asset *updated)
{
    /* Only the bundled, exact previous test is eligible. Preserve it first;
     * an unknown target or conflicting backup/stage is never overwritten. */
    unsigned char *old = kalloc_data(original->raw_bytes, Z_WAITOK);
    int error = old ? decode_asset(original, old) : ENOMEM;
    if (!error) error = install_file(original, old);
    if (old) kfree_data(old, original->raw_bytes);
    struct pearl_gpu_asset stage = *updated;
    stage.path = !strcmp(original->path, "/usr/libexec/gpu-test.pearl-v16-original") ?
        "/usr/libexec/gpu-test.pearl-stage-v17" :
        !strcmp(original->path, "/usr/libexec/gpu-test.pearl-v15-original") ?
        "/usr/libexec/gpu-test.pearl-stage-v16" :
        !strcmp(original->path, "/usr/libexec/gpu-test.pearl-v13-original") ?
        "/usr/libexec/gpu-test.pearl-stage-v14" :
        !strcmp(original->path, "/usr/libexec/gpu-test.pearl-v12-original") ?
        "/usr/libexec/gpu-test.pearl-stage-v13" :
        !strcmp(original->path, "/usr/libexec/gpu-test.pearl-v11-original") ?
        "/usr/libexec/gpu-test.pearl-stage-v12" :
        !strcmp(original->path, "/usr/libexec/gpu-test.pearl-v10-original") ?
        "/usr/libexec/gpu-test.pearl-stage-v11" :
        !strcmp(original->path, "/usr/libexec/gpu-test.pearl-v9-original") ?
        "/usr/libexec/gpu-test.pearl-stage-v10" :
        !strcmp(original->path, "/usr/libexec/gpu-test.pearl-v8-original") ?
        "/usr/libexec/gpu-test.pearl-stage-v9" :
        !strcmp(original->path, "/usr/libexec/gpu-test.pearl-v7-original") ?
        "/usr/libexec/gpu-test.pearl-stage-v8" :
        !strcmp(original->path, "/usr/libexec/gpu-test.pearl-v6-original") ?
        "/usr/libexec/gpu-test.pearl-stage-v7" :
        !strcmp(original->path, "/usr/libexec/gpu-test.pearl-v5-original") ?
        "/usr/libexec/gpu-test.pearl-stage-v6" :
        !strcmp(original->path, "/usr/libexec/gpu-test.pearl-v4-original") ?
        "/usr/libexec/gpu-test.pearl-stage-v5" :
        !strcmp(original->path, "/usr/libexec/gpu-test.pearl-v3-original") ?
        "/usr/libexec/gpu-test.pearl-stage-v4" :
        !strcmp(original->path, "/usr/libexec/gpu-test.pearl-v2-original") ?
        "/usr/libexec/gpu-test.pearl-stage-v3" : "/usr/libexec/gpu-test.pearl-stage-v2";
    if (!error) error = activate_file("/usr/libexec/gpu-test", original, &stage);
    return error;
}

/* Replace the exact known registrar without carrying its 16 MiB again. The
 * target is identified by size, owner, mode and digest before the atomic
 * exchange; the exchanged old file stays at the one-shot stage path. */
static int upgrade_root(const struct pearl_gpu_asset *updated)
{
    vfs_context_t ctx = vfs_context_current();
    vnode_t target = NULL, stage = NULL;
    struct pearl_gpu_asset staged = *updated;
    unsigned char digest[32];
    uint64_t previous_bytes = 0;
    unsigned char *fresh = kalloc_data(updated->raw_bytes, Z_WAITOK);
    int error = fresh ? decode_asset(updated, fresh) : ENOMEM;
    int flags = FREAD | FWRITE | O_NOFOLLOW;
    if (!error) error = vnode_open("/usr/libexec/gpu-test", flags, 0, 0, &target, ctx);
    if (!error) {
        struct vnode_attr va;
        VATTR_INIT(&va);
        VATTR_WANTED(&va, va_data_size);
        VATTR_WANTED(&va, va_uid);
        VATTR_WANTED(&va, va_gid);
        VATTR_WANTED(&va, va_mode);
        error = vnode_getattr(target, &va, ctx);
        if (!error && (vnode_vtype(target) != VREG || va.va_uid != 0 || va.va_gid != 0 ||
            (va.va_mode & 07777) != 0755))
            error = EEXIST;
        if (!error) {
            int check_error = check_asset_file(target, updated, fresh);
            if (!check_error) goto done;
            if (check_error != EEXIST) error = check_error;
        }
        if (!error && va.va_data_size != (off_t)PEARL_PREVIOUS_ROOT_BYTES &&
            va.va_data_size != (off_t)PEARL_CAPTURED_ROOT_BYTES &&
            va.va_data_size != (off_t)PEARL_SYSAPPS_PREVIOUS_ROOT_BYTES &&
            va.va_data_size != (off_t)PEARL_U12_ROOT_BYTES) error = EEXIST;
        if (!error) previous_bytes = va.va_data_size;
    }
    if (!error) {
        error = pearl_sha256_file(target, previous_bytes, digest);
        if (!error && !previous_root_matches(previous_bytes, digest)) error = EEXIST;
    }
    staged.path = PEARL_ROOT_STAGE_PATH;
    if (!error) error = install_file(&staged, fresh);
    if (!error) error = vnode_open(staged.path, flags, 0, 0, &stage, ctx);
    if (!error) error = check_file(stage, fresh, updated->raw_bytes);
    if (!error && vnode_mount(target) != vnode_mount(stage)) error = EXDEV;
    if (!error) error = VNOP_EXCHANGE(target, stage, 0, ctx);
    if (!error) error = VNOP_FSYNC(target, MNT_WAIT, ctx);
    if (!error) error = VNOP_FSYNC(stage, MNT_WAIT, ctx);
    if (!error) {
        vnode_t check = NULL;
        error = vnode_open("/usr/libexec/gpu-test", FREAD | O_NOFOLLOW, 0, 0, &check, ctx);
        if (!error) {
            error = check_file(check, fresh, updated->raw_bytes);
            int e = vnode_close(check, FREAD | O_NOFOLLOW, ctx);
            if (!error) error = e;
        }
    }
done:
    if (stage) {
        int e = vnode_close(stage, flags, ctx);
        if (!error) error = e;
    }
    if (target) {
        int e = vnode_close(target, flags, ctx);
        if (!error) error = e;
    }
    if (fresh) kfree_data(fresh, updated->raw_bytes);
    return error;
}

/* Remove a file by path. Used to give an upgraded library a fresh vnode: the
 * old vnode keeps the code-signature blob that F_ADDFILESIGS attached to the
 * previous contents, and a later add of a different signature on that vnode is
 * refused with EALREADY before dyld ever sees the embedded signature. */
static int unlink_path(const char *path, vnode_t expected)
{
    vfs_context_t ctx = vfs_context_current();
    vnode_t vp = NULL;
    int error = vnode_lookup(path, VNODE_LOOKUP_NOFOLLOW, &vp, ctx);
    if (error) return error == ENOENT && !expected ? 0 : error;
    if (vnode_vtype(vp) != VREG || (expected && vp != expected)) {
        vnode_put(vp);
        return EEXIST;
    }
    const char *name = strrchr(path, '/');
    if (!name || !name[1]) {
        vnode_put(vp);
        return EINVAL;
    }
    ++name;
    vnode_t dvp = vnode_getparent(vp);
    if (dvp) {
        struct componentname cn;
        memset(&cn, 0, sizeof(cn));
        cn.cn_nameptr = __DECONST(char *, name);
        cn.cn_namelen = (unsigned)strlen(name);
        error = VNOP_REMOVE(dvp, vp, &cn, 0, ctx);
        vnode_put(dvp);
    } else error = ENOTDIR;
    vnode_put(vp);
    return error;
}

static int check_asset_path(const struct pearl_gpu_asset *a, const unsigned char *data,
    vnode_t same_mount, int *present)
{
    vfs_context_t ctx = vfs_context_current();
    vnode_t vp = NULL;
    int flags = FREAD | O_NOFOLLOW;
    *present = 0;
    int error = vnode_open(a->path, flags, 0, 0, &vp, ctx);
    if (error == ENOENT) return 0;
    if (!error) {
        *present = 1;
        error = check_asset_file(vp, a, data);
        if (!error && same_mount && vnode_mount(vp) != vnode_mount(same_mount)) error = EXDEV;
        if (!error) error = VNOP_FSYNC(vp, MNT_WAIT, ctx);
        int e = vnode_close(vp, flags, ctx);
        if (!error) error = e;
    }
    return error;
}

/* A repair of already-current bytes may find either the original captured
 * library or a backup of those current bytes. Both are exact known files;
 * neither is overwritten. A normal old-to-new upgrade requires the former. */
static int check_panvk_backup(const struct pearl_gpu_asset *updated, const unsigned char *fresh,
    vnode_t same_mount, int *kind)
{
    vfs_context_t ctx = vfs_context_current();
    vnode_t vp = NULL;
    int flags = FREAD | O_NOFOLLOW;
    *kind = 0;
    int error = vnode_open(PEARL_PANVK_BACKUP_PATH, flags, 0, 0, &vp, ctx);
    if (error == ENOENT) return 0;
    if (!error) {
        struct vnode_attr va;
        VATTR_INIT(&va);
        VATTR_WANTED(&va, va_data_size);
        VATTR_WANTED(&va, va_uid);
        VATTR_WANTED(&va, va_gid);
        VATTR_WANTED(&va, va_mode);
        error = vnode_getattr(vp, &va, ctx);
        if (!error && (vnode_vtype(vp) != VREG || va.va_uid != 0 || va.va_gid != 0 ||
            (va.va_mode & 07777) != 0644)) error = EEXIST;
        if (!error && same_mount && vnode_mount(vp) != vnode_mount(same_mount)) error = EXDEV;
        if (!error && va.va_data_size == updated->raw_bytes) {
            error = check_file(vp, fresh, updated->raw_bytes);
            if (!error) *kind = 2;
            else if (error == EEXIST) error = 0;
        }
        if (!error && !*kind) {
            unsigned char digest[32];
            if (va.va_data_size != PEARL_PREVIOUS_PANVK_BYTES) error = EEXIST;
            else error = pearl_sha256_file(vp, PEARL_PREVIOUS_PANVK_BYTES, digest);
            if (!error) *kind = previous_panvk_kind(digest);
            if (!error && !*kind) error = EEXIST;
        }
        if (!error) error = VNOP_FSYNC(vp, MNT_WAIT, ctx);
        int e = vnode_close(vp, flags, ctx);
        if (!error) error = e;
    }
    return error;
}

static int sync_parent(vnode_t vp)
{
    vnode_t parent = vnode_getparent(vp);
    if (!parent) return ENOTDIR;
    int error = VNOP_FSYNC(parent, MNT_WAIT, vfs_context_current());
    vnode_put(parent);
    return error;
}

/* The captured xaga119 library is backed up and read back before its pathname
 * is removed. The verified new stage is kept as well. Creating the active
 * file exclusively gives dyld a fresh vnode without VNOP_EXCHANGE, which
 * would retain the old vnode's F_ADDFILESIGS cache and fail with EALREADY. */
static int upgrade_panvk(const struct pearl_gpu_asset *updated, const unsigned char *fresh)
{
    const char *target_path = "/usr/lib/libpearl-panvk.dylib";
    vfs_context_t ctx = vfs_context_current();
    vnode_t target = NULL, replacement = NULL, marker_vp = NULL;
    struct pearl_gpu_asset staged = *updated, backup = *updated, marker = *updated;
    unsigned char digest[32];
    unsigned char *old = NULL;
    const unsigned char *snapshot = NULL;
    unsigned snapshot_bytes = 0;
    int flags = FREAD | O_NOFOLLOW;
    int error = strcmp(updated->path, target_path) || updated->mode != 0644 ? EINVAL : 0;
    int target_fresh = 0, target_previous = 0, removed = 0;
    int stage_present = 0, marker_present = 0, backup_kind = 0;
    int replacement_held = 0, marker_held = 0;
    staged.path = PEARL_PANVK_STAGE_PATH;
    backup.path = PEARL_PANVK_BACKUP_PATH;
    marker.path = PEARL_PANVK_MARKER_PATH;
    marker.mode = 0600;
    marker.raw_bytes = sizeof(digest);
    struct pearl_sha256 sha;
    pearl_sha256_init(&sha);
    pearl_sha256_update(&sha, fresh, updated->raw_bytes);
    pearl_sha256_final(&sha, digest);
    if (!error) error = vnode_open(target_path, flags, 0, 0, &target, ctx);
    if (error == ENOENT) error = 0;
    if (!error && target) {
        struct vnode_attr va;
        VATTR_INIT(&va);
        VATTR_WANTED(&va, va_uid);
        VATTR_WANTED(&va, va_gid);
        VATTR_WANTED(&va, va_mode);
        VATTR_WANTED(&va, va_data_size);
        error = vnode_getattr(target, &va, ctx);
        if (!error && (vnode_vtype(target) != VREG || va.va_uid != 0 || va.va_gid != 0 ||
            (va.va_mode & 07777) != 0644)) error = EEXIST;
        if (!error && va.va_data_size == (off_t)updated->raw_bytes) {
            error = check_file(target, fresh, updated->raw_bytes);
            if (!error) target_fresh = 1;
            else if (error == EEXIST) error = 0;
        }
        if (!error && !target_fresh) {
            if (va.va_data_size != (off_t)PEARL_PREVIOUS_PANVK_BYTES) error = EEXIST;
            else {
                old = kalloc_data(PEARL_PREVIOUS_PANVK_BYTES, Z_WAITOK);
                if (!old) error = ENOMEM;
                pearl_sha256_init(&sha);
                for (unsigned off = 0; !error && off < PEARL_PREVIOUS_PANVK_BYTES;) {
                    unsigned n = PEARL_PREVIOUS_PANVK_BYTES - off;
                    if (n > 65536) n = 65536;
                    int resid = 0;
                    error = vn_rdwr(UIO_READ, target, (caddr_t)(old + off), n, off,
                        UIO_SYSSPACE, IO_NOAUTH, vfs_context_ucred(ctx), &resid, current_proc());
                    if (!error && resid) error = EIO;
                    if (!error) pearl_sha256_update(&sha, old + off, n);
                    off += n;
                }
                unsigned char previous_digest[32];
                if (!error) pearl_sha256_final(&sha, previous_digest);
                if (!error) target_previous = previous_panvk_kind(previous_digest);
                if (!error && !target_previous) error = EEXIST;
            }
        }
    }
    if (!error) error = check_asset_path(&marker, digest, target, &marker_present);
    if (!error) error = check_asset_path(&staged, fresh, target, &stage_present);
    if (!error) error = check_panvk_backup(updated, fresh, target, &backup_kind);
    if (!error && marker_present && !target_fresh) error = EEXIST;
    if (!error && marker_present) goto done; /* exact bytes and fresh-vnode marker */
    if (!error && target_previous && backup_kind && backup_kind != target_previous) error = EEXIST;
    if (!error) error = install_file(&staged, fresh);
    if (!error && target) {
        snapshot = target_previous ? old : fresh;
        snapshot_bytes = target_previous ? PEARL_PREVIOUS_PANVK_BYTES : updated->raw_bytes;
        backup.raw_bytes = snapshot_bytes;
        if (!backup_kind) error = install_file(&backup, snapshot);
        /* Existing old backups are kept when repairing already-current bytes. */
        if (!error) error = check_panvk_backup(updated, fresh, target, &backup_kind);
        if (!error && !backup_kind) error = EIO;
        if (!error) error = check_asset_file(target, &backup, snapshot);
        if (!error) error = sync_parent(target);
        if (!error) error = unlink_path(target_path, target);
        if (!error) removed = 1;
    }
    if (!error) error = create_fresh_file(updated, fresh, &replacement);
    if (replacement) {
        int e = vnode_get(replacement);
        if (!e) replacement_held = 1;
        if (!error) error = e;
    }
    if (!error) error = sync_parent(replacement);
    if (!error) error = create_fresh_file(&marker, digest, &marker_vp);
    if (marker_vp) {
        int e = vnode_get(marker_vp);
        if (!e) marker_held = 1;
        if (!error) error = e;
    }
    if (!error) error = sync_parent(marker_vp);
done:
    if (marker_vp) {
        int e = vnode_close(marker_vp, FREAD | FWRITE, ctx);
        if (!error) error = e;
    }
    if (replacement) {
        int e = vnode_close(replacement, FREAD | FWRITE, ctx);
        if (!error) error = e;
    }
    if (target) {
        int e = vnode_close(target, flags, ctx);
        if (!error) error = e;
    }
    /* A failed replacement removes only vnodes created by this invocation.
     * The verified backup is never removed, including if recovery also fails. */
    if (error && (removed || replacement)) {
        int recovery_error = 0;
        if (marker_vp) recovery_error = unlink_path(marker.path, marker_vp);
        if (replacement) {
            int e = unlink_path(target_path, replacement);
            if (!recovery_error) recovery_error = e;
        }
        if (removed) {
            vnode_t restored = NULL;
            backup.path = target_path;
            int e = create_fresh_file(&backup, snapshot, &restored);
            if (!e) e = sync_parent(restored);
            if (restored) {
                int close_error = vnode_close(restored, FREAD | FWRITE, ctx);
                if (!e) e = close_error;
            }
            if (!recovery_error) recovery_error = e;
        }
        printf("YukinoXNU: PanVK replacement rollback error=%d (backup retained)\n", recovery_error);
    }
    if (marker_held) vnode_put(marker_vp);
    if (replacement_held) vnode_put(replacement);
    if (old) kfree_data(old, PEARL_PREVIOUS_PANVK_BYTES);
    printf("YukinoXNU: PanVK ra4 upgrade error=%d\n", error);
    return error;
}

void pearl_gpu_install(void)
{
    int enabled = 0, writable = 0, probe = 0, replace = 0;
    PE_parse_boot_argn("mali-test", &enabled, sizeof(enabled));
    PE_parse_boot_argn("yukino-root-rw", &writable, sizeof(writable));
    PE_parse_boot_argn("yukino-gpu-probe", &probe, sizeof(probe));
    PE_parse_boot_argn("yukino-metal-replace", &replace, sizeof(replace));
    PE_parse_boot_argn("ymr", &replace, sizeof(replace));
#if __has_include("pearl_statusbar_update.inc")
    if (writable == 1) install_statusbar_update();
#endif
#if __has_include("pearl_wallpaper_update.inc")
    if (writable == 1) install_wallpaper_update();
#endif
#if __has_include("pearl_wallpaper_metal.inc")
    if (writable == 1) install_wallpaper_metal();
#endif
#if __has_include("pearl_wallpaper_limits.inc")
    if (writable == 1) install_wallpaper_limits();
#endif
#if __has_include("pearl_wallpaper_media.inc")
    if (writable == 1) install_wallpaper_media();
#endif
    if (enabled != 1 || writable != 1 || probe != 9) return;
    printf("YukinoXNU: GPU userland installer entered after root mount\n");
    if (replace == 1) remove_previous_gpu_files();
    const struct pearl_gpu_asset *assets = NULL;
    unsigned count = pearl_gpu_bundle(&assets);
    static const char *const paths[] = {
        "/usr/lib/libpearl-tiny.dylib", "/usr/lib/libpearl-panvk.dylib",
        "/usr/libexec/gpu-test", "/System/Library/LaunchDaemons/org.pearl.gpu-test.plist",
        "/System/Library/xpc/launchd.plist.pearl-original", "/System/Library/xpc/launchd.plist.pearl-gpu",
        "/usr/libexec/gpu-test.pearl-original", "/usr/libexec/gpu-test.pearl-v2-original"
    };
    if (!assets || (count != 4 && count != 6 && count != 7 && count != 8)) {
        printf("YukinoXNU: GPU userland bundle unavailable; launchd continues\n");
        return;
    }
    // Validate every descriptor before any write; fixed paths and order only.
    unsigned files = count >= 6 ? 5 : 4;
    for (unsigned i = 0; i < count; ++i) {
        const struct pearl_gpu_asset *a = &assets[i];
        if (!a->path || (strcmp(a->path, paths[i]) &&
            !(i == 7 && (!strcmp(a->path, "/usr/libexec/gpu-test.pearl-v3-original") ||
                        !strcmp(a->path, "/usr/libexec/gpu-test.pearl-v4-original") ||
                        !strcmp(a->path, "/usr/libexec/gpu-test.pearl-v5-original") ||
                        !strcmp(a->path, "/usr/libexec/gpu-test.pearl-v6-original") ||
                        !strcmp(a->path, "/usr/libexec/gpu-test.pearl-v7-original") ||
                        !strcmp(a->path, "/usr/libexec/gpu-test.pearl-v8-original") ||
                        !strcmp(a->path, "/usr/libexec/gpu-test.pearl-v9-original") ||
                        !strcmp(a->path, "/usr/libexec/gpu-test.pearl-v10-original") ||
                        !strcmp(a->path, "/usr/libexec/gpu-test.pearl-v11-original") ||
                        !strcmp(a->path, "/usr/libexec/gpu-test.pearl-v12-original") ||
                        !strcmp(a->path, "/usr/libexec/gpu-test.pearl-v13-original") ||
                        !strcmp(a->path, "/usr/libexec/gpu-test.pearl-v15-original") ||
                        !strcmp(a->path, "/usr/libexec/gpu-test.pearl-v16-original")))) || !a->compressed ||
            !a->compressed_bytes || a->compressed_bytes > 8 * 1024 * 1024 ||
            !a->raw_bytes || a->raw_bytes > 24 * 1024 * 1024 ||
            a->mode != (i == 2 || i >= 6 ? 0755U : 0644U)) {
            printf("YukinoXNU: GPU userland bundle descriptor rejected index=%u\n", i);
            return;
        }
    }
    for (unsigned i = 0; i < files; ++i) {
        const struct pearl_gpu_asset *a = &assets[i];
        unsigned char *raw = kalloc_data(a->raw_bytes, Z_WAITOK);
        int error = raw ? 0 : ENOMEM;
        if (!error) {
            printf("YukinoXNU: GPU userland inflate begin index=%u bytes=%u\n", i, a->raw_bytes);
            error = decode_asset(a, raw);
            printf("YukinoXNU: GPU userland inflate end index=%u error=%d\n", i, error);
            if (!error) error = i == 1 ? upgrade_panvk(a, raw) : install_file(a, raw);
            kfree_data(raw, a->raw_bytes);
            if (error == EEXIST && i == 2) {
                if (count >= 7) error = upgrade_test(&assets[count - 1], a);
                else error = upgrade_root(a);
            }
        }
        printf("YukinoXNU: GPU userland install %s bytes=%u error=%d\n", a->path, a->raw_bytes, error);
        if (error) return; // No launch job is published after any failed asset.
    }
    if (count >= 6) {
        int error = activate_cache(&assets[4], &assets[5]);
        printf("YukinoXNU: GPU userland launchd cache activation error=%d (original backup retained)\n", error);
        if (error) return;
    }
    printf("YukinoXNU: GPU userland test installed; finite launch job ready\n");
}
