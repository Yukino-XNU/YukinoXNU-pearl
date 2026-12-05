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
#include <sys/namei.h>
#include <sys/uio.h>
#include <lk/pearl_gpu_assets.h>

__attribute__((weak)) unsigned pearl_gpu_bundle(const struct pearl_gpu_asset **assets)
{
    *assets = NULL;
    return 0;
}

__attribute__((weak)) unsigned pearl_metal_bundle(const struct pearl_gpu_asset **assets)
{
    *assets = NULL;
    return 0;
}

__attribute__((weak)) unsigned pearl_launchd_cache(const struct pearl_gpu_asset **assets)
{
    *assets = NULL;
    return 0;
}

static int ensure_directory_path(const char *path);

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

/* The shipped PortraitFilters.cifilter is a precompiled CI library whose
 * kernels the PearlMetal frontend cannot materialize.  CoreImage then
 * terminates mediaserverd with an uncaught C++ exception while stitching the
 * missing bitcode.  The wallpaper and normal filters do not use this bundle;
 * move it out of CoreImage's .cifilter scan path once, reversibly. */
static void disable_portrait_filters(void)
{
    const char *dir = "/System/Library/CoreImage";
    const char *from_name = "PortraitFilters.cifilter";
    const char *to_name = "PortraitFilters.cifilter.disabled";
    char from_path[256], to_path[256];
    if (snprintf(from_path, sizeof(from_path), "%s/%s", dir, from_name) >= (int)sizeof(from_path) ||
        snprintf(to_path, sizeof(to_path), "%s/%s", dir, to_name) >= (int)sizeof(to_path)) return;
    vfs_context_t ctx = vfs_context_current();
    vnode_t parent = NULL, source = NULL, target = NULL;
    int error = vnode_lookup(dir, 0, &parent, ctx);
    if (error) goto out;
    error = vnode_lookup(from_path, 0, &source, ctx);
    if (error == ENOENT) { error = 0; goto out; } /* already disabled */
    if (!error && vnode_vtype(source) != VDIR) error = EINVAL;
    if (!error && vnode_lookup(to_path, 0, &target, ctx) == 0) error = EALREADY;
    else if (error == ENOENT) error = 0;
    if (!error && vnode_mount(parent) != vnode_mount(source)) error = EXDEV;
    if (!error) {
        struct componentname fcn, tcn;
        memset(&fcn, 0, sizeof(fcn)); memset(&tcn, 0, sizeof(tcn));
        fcn.cn_nameiop = DELETE; tcn.cn_nameiop = RENAME;
        fcn.cn_flags = tcn.cn_flags = ISLASTCN;
        fcn.cn_nameptr = fcn.cn_pnbuf = __DECONST(char *, from_name);
        tcn.cn_nameptr = tcn.cn_pnbuf = __DECONST(char *, to_name);
        fcn.cn_namelen = (int)strlen(from_name); fcn.cn_pnlen = fcn.cn_namelen + 1;
        tcn.cn_namelen = (int)strlen(to_name); tcn.cn_pnlen = tcn.cn_namelen + 1;
        error = VNOP_RENAME(parent, source, &fcn, parent, NULL, &tcn, ctx);
        if (!error) {
            vnode_update_identity(source, parent, to_name, tcn.cn_namelen, 0,
                VNODE_UPDATE_NAME | VNODE_UPDATE_PARENT);
            cache_purge_negatives(parent);
            (void)VNOP_FSYNC(parent, MNT_WAIT, ctx);
        }
    }
out:
    printf("YukinoXNU: PortraitFilters disable error=%d\n", error);
    if (target) vnode_put(target);
    if (source) vnode_put(source);
    if (parent) vnode_put(parent);
}

static void remove_previous_gpu_files(void)
{
    remove_exact_file("/usr/libexec", "gpu-test", 16683376);
    remove_exact_file("/System/Library/Extensions/PearlMetal.bundle",
        "PearlMetal", 16219600);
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
        /* The HFS root carries Apple's wheel/admin gid (80) on
         * /System/Library/xpc/launchd.plist; accept it as well as root. */
        if (!error && (vnode_vtype(target) != VREG || va.va_uid != 0 ||
            (va.va_gid != 0 && va.va_gid != 80) ||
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

__attribute__((unused)) static int rename_same_dir(const char *path, const char *new_name)
{
    const char *slash = strrchr(path, '/');
    if (!slash || !new_name || slash[1] == 0) return EINVAL;
    char dir[256];
    size_t dirlen = (size_t)(slash - path);
    if (dirlen == 0 || dirlen >= sizeof(dir)) return EINVAL;
    memcpy(dir, path, dirlen); dir[dirlen] = 0;
    vfs_context_t ctx = vfs_context_current();
    vnode_t parent = NULL, source = NULL, target = NULL;
    int error = vnode_lookup(path, 0, &source, ctx);
    if (error) return error;
    if (vnode_lookup(dir, 0, &parent, ctx)) { vnode_put(source); return ENOENT; }
    char target_path[320];
    if (snprintf(target_path, sizeof(target_path), "%s/%s", dir, new_name) >= (int)sizeof(target_path)) {
        error = EINVAL; goto out;
    }
    if (vnode_lookup(target_path, 0, &target, ctx) == 0) { error = EEXIST; goto out; }
    error = 0;
    {
        struct componentname fcn, tcn;
        memset(&fcn, 0, sizeof(fcn)); memset(&tcn, 0, sizeof(tcn));
        fcn.cn_nameiop = DELETE; tcn.cn_nameiop = RENAME;
        fcn.cn_flags = tcn.cn_flags = ISLASTCN;
        fcn.cn_nameptr = fcn.cn_pnbuf = __DECONST(char *, slash + 1);
        tcn.cn_nameptr = tcn.cn_pnbuf = __DECONST(char *, new_name);
        fcn.cn_namelen = (int)strlen(slash + 1); fcn.cn_pnlen = fcn.cn_namelen + 1;
        tcn.cn_namelen = (int)strlen(new_name); tcn.cn_pnlen = tcn.cn_namelen + 1;
        error = VNOP_RENAME(parent, source, &fcn, parent, NULL, &tcn, ctx);
        if (!error) {
            vnode_update_identity(source, parent, new_name, tcn.cn_namelen, 0,
                VNODE_UPDATE_NAME | VNODE_UPDATE_PARENT);
            cache_purge_negatives(parent);
            (void)VNOP_FSYNC(parent, MNT_WAIT, ctx);
        }
    }
out:
    if (target) vnode_put(target);
    if (parent) vnode_put(parent);
    vnode_put(source);
    return error;
}

__attribute__((unused)) static int force_write_file(const struct pearl_gpu_asset *a, const unsigned char *data)
{
    vfs_context_t ctx = vfs_context_current();
    vnode_t vp = NULL;
    int flags = FREAD | FWRITE | O_NOFOLLOW;
    int error = vnode_open(a->path, flags, a->mode, 0, &vp, ctx);
    if (error) return error;
    struct vnode_attr va;
    VATTR_INIT(&va); VATTR_SET(&va, va_data_size, 0);
    error = vnode_setattr(vp, &va, ctx);
    int resid = 0;
    if (!error) error = vn_rdwr(UIO_WRITE, vp, (caddr_t)data, a->raw_bytes, 0,
        UIO_SYSSPACE, IO_NOAUTH | IO_SYNC, vfs_context_ucred(ctx), &resid, current_proc());
    if (!error && resid) error = EIO;
    VATTR_INIT(&va); VATTR_SET(&va, va_uid, 0); VATTR_SET(&va, va_gid, 0);
    VATTR_SET(&va, va_mode, (mode_t)a->mode);
    if (!error) error = vnode_setattr(vp, &va, ctx);
    if (!error) error = VNOP_FSYNC(vp, MNT_WAIT, ctx);
    int closed = vnode_close(vp, flags, ctx);
    if (!error) error = closed;
    return error;
}


#if __has_include("pearl_lsdb_restore.inc")
#include "pearl_lsdb_restore.inc"

/* One-shot recovery for the LaunchServices store: restore the captured
 * pre-rebuild database before launchd, then give it the owner and mode lsd
 * expects. A marker makes later boots leave the live database alone. */
static int lsdb_marker_present(const char *path)
{
    vnode_t vp = NULL;
    if (vnode_lookup(path, 0, &vp, vfs_context_current())) return 0;
    vnode_put(vp);
    return 1;
}

static int lsdb_make_mobile(void)
{
    vfs_context_t ctx = vfs_context_current();
    vnode_t vp = NULL;
    int error = vnode_open(lsdb_restore.path, FREAD | FWRITE | O_NOFOLLOW, 0, 0, &vp, ctx);
    if (!error) {
        struct vnode_attr va;
        VATTR_INIT(&va);
        VATTR_SET(&va, va_uid, 501);
        VATTR_SET(&va, va_gid, 501);
        VATTR_SET(&va, va_mode, 0660);
        error = vnode_setattr(vp, &va, ctx);
        if (!error) error = VNOP_FSYNC(vp, MNT_WAIT, ctx);
        int closed = vnode_close(vp, FREAD | FWRITE, ctx);
        if (!error) error = closed;
    }
    return error;
}

static void restore_lsdb_asset(void)
{
    int enabled = 0;
    if (!PE_parse_boot_argn("yukino-restore-lsdb", &enabled, sizeof(enabled)) || enabled != 1)
        return;
    static const char marker[] = "/private/var/tmp/pearl-lsdb-restored";
    if (lsdb_marker_present(marker)) {
        printf("YukinoXNU: LSDB restore already recorded\n");
        return;
    }
    unsigned char *raw = kalloc_data(lsdb_restore.raw_bytes, Z_WAITOK);
    int error = raw ? decode_asset(&lsdb_restore, raw) : ENOMEM;
    if (!error) {
        error = install_file(&lsdb_restore, raw);
        if (error == EEXIST) error = force_write_file(&lsdb_restore, raw);
    }
    if (!error) error = lsdb_make_mobile();
    if (raw) kfree_data(raw, lsdb_restore.raw_bytes);
    printf("YukinoXNU: LSDB restore bytes=%u error=%d\n", lsdb_restore.raw_bytes, error);
    if (!error) {
        vfs_context_t ctx = vfs_context_current();
        vnode_t vp = NULL;
        if (!vnode_open(marker, FWRITE | O_CREAT | O_EXCL | O_NOFOLLOW, 0600, 0, &vp, ctx))
            (void)vnode_close(vp, FWRITE, ctx);
    }
}
#endif

static int remove_file_path(const char *path)
{
    const char *slash = strrchr(path, '/');
    if (!slash || slash[1] == 0) return EINVAL;
    char dir[256];
    size_t dirlen = (size_t)(slash - path);
    if (dirlen == 0 || dirlen >= sizeof(dir)) return EINVAL;
    memcpy(dir, path, dirlen); dir[dirlen] = 0;
    vfs_context_t ctx = vfs_context_current();
    vnode_t parent = NULL, vp = NULL;
    int error = vnode_lookup(path, 0, &vp, ctx);
    if (error) return error;
    if (vnode_lookup(dir, 0, &parent, ctx)) { vnode_put(vp); return ENOENT; }
    struct componentname cn;
    memset(&cn, 0, sizeof(cn));
    cn.cn_nameiop = DELETE; cn.cn_flags = ISLASTCN;
    cn.cn_nameptr = cn.cn_pnbuf = __DECONST(char *, slash + 1);
    cn.cn_namelen = (int)strlen(slash + 1); cn.cn_pnlen = cn.cn_namelen + 1;
    error = VNOP_REMOVE(parent, vp, &cn, 0, ctx);
    if (!error) { cache_purge_negatives(parent); (void)VNOP_FSYNC(parent, MNT_WAIT, ctx); }
    vnode_put(parent); vnode_put(vp);
    return error;
}

#if __has_include("pearl_diag_update.inc")
#include "pearl_diag_update.inc"
/* Restore through a fresh executable vnode. Never remove the real program
 * first: repeated boots, missing backups and interrupted renames must leave
 * either the old diagnostic or the complete real executable at the target. */
static int restore_diag_program(const struct pearl_gpu_asset *original)
{
    static const char path[] = "/usr/libexec/gpu-test";
    static const char stage_path[] = "/usr/libexec/gpu-test.pearl-diag-restore-v1-stage";
    if (!original || strcmp(original->path, path) || !original->raw_bytes ||
        original->raw_bytes > 32U * 1024U * 1024U || original->mode != 0755) return EINVAL;
    unsigned char *data = kalloc_data(original->raw_bytes, Z_WAITOK);
    unsigned char *diag = NULL;
    if (!data) return ENOMEM;
    int error = decode_asset(original, data), stage_flags = FREAD | O_NOFOLLOW;
    int created = 0, moved = 0;
    vfs_context_t ctx = vfs_context_current();
    vnode_t parent = NULL, target = NULL, staged = NULL, check = NULL;
    struct pearl_gpu_asset stage = *original; stage.path = stage_path;
    if (!error) {
        error = vnode_open(path, FREAD | O_NOFOLLOW, 0, 0, &target, ctx);
        if (error == ENOENT) error = 0;
        else if (!error && !check_asset_file(target, original, data)) goto out;
    }
    if (!error && target) {
        diag = kalloc_data(pearl_diag2_binary.raw_bytes, Z_WAITOK);
        error = diag ? decode_asset(&pearl_diag2_binary, diag) : ENOMEM;
        if (!error) error = check_asset_file(target, &pearl_diag2_binary, diag);
    }
    if (!error) error = vnode_lookup("/usr/libexec", VNODE_LOOKUP_NOFOLLOW, &parent, ctx);
    if (!error) {
        error = vnode_open(stage_path, stage_flags, 0, 0, &staged, ctx);
        if (!error) error = check_asset_file(staged, &stage, data);
        else if (error == ENOENT) {
            stage_flags = FREAD | FWRITE | O_CREAT | O_EXCL | O_NOFOLLOW;
            error = create_fresh_file(&stage, data, &staged);
            created = staged != NULL;
        }
    }
    if (!error) error = check_asset_file(staged, &stage, data);
    if (!error && (staged == target || vnode_mount(staged) != vnode_mount(parent))) error = EXDEV;
    if (!error) {
        int found = vnode_lookup(path, VNODE_LOOKUP_NOFOLLOW, &check, ctx);
        if (target ? (found || check != target) : found != ENOENT) error = EEXIST;
    }
    if (check) { vnode_put(check); check = NULL; }
    if (!error) {
        char from[] = "gpu-test.pearl-diag-restore-v1-stage", to[] = "gpu-test";
        struct componentname fcn, tcn;
        memset(&fcn, 0, sizeof(fcn)); memset(&tcn, 0, sizeof(tcn));
        fcn.cn_nameiop = DELETE; tcn.cn_nameiop = RENAME;
        fcn.cn_flags = tcn.cn_flags = ISLASTCN;
        fcn.cn_nameptr = fcn.cn_pnbuf = from; tcn.cn_nameptr = tcn.cn_pnbuf = to;
        fcn.cn_namelen = (int)strlen(from); fcn.cn_pnlen = fcn.cn_namelen + 1;
        tcn.cn_namelen = (int)strlen(to); tcn.cn_pnlen = tcn.cn_namelen + 1;
        error = VNOP_RENAME(parent, staged, &fcn, parent, target, &tcn, ctx);
        if (!error) {
            moved = 1;
            vnode_update_identity(staged, parent, to, tcn.cn_namelen, 0,
                VNODE_UPDATE_NAME | VNODE_UPDATE_PARENT);
            cache_purge_negatives(parent);
            error = VNOP_FSYNC(parent, MNT_WAIT, ctx);
        }
    }
    if (!error) error = vnode_open(path, FREAD | O_NOFOLLOW, 0, 0, &check, ctx);
    if (!error) error = check_asset_file(check, original, data);
    if (check) { int closed = vnode_close(check, FREAD | O_NOFOLLOW, ctx); if (!error) error = closed; check = NULL; }
out:
    if (created && !moved && staged) (void)remove_file_path(stage_path);
    if (staged) { int closed = vnode_close(staged, stage_flags, ctx); if (!error) error = closed; }
    if (target) { int closed = vnode_close(target, FREAD | O_NOFOLLOW, ctx); if (!error) error = closed; }
    if (parent) vnode_put(parent);
    if (diag) kfree_data(diag, pearl_diag2_binary.raw_bytes);
    kfree_data(data, original->raw_bytes);
    return error;
}

static void install_diag(void)
{
    int restore = 0;
    PE_parse_boot_argn("diag-restore", &restore, sizeof(restore));
    if (restore != 1) return;
    const struct pearl_gpu_asset *assets = NULL, *original = NULL;
    unsigned count = pearl_gpu_bundle(&assets);
    for (unsigned i = 0; i < count; ++i)
        if (!strcmp(assets[i].path, "/usr/libexec/gpu-test")) { original = &assets[i]; break; }
    int error = original ? restore_diag_program(original) : ENOENT;
    printf("PearlDiag: restore real executable error=%d; diagnostic install disabled\n", error);
}
#endif
#if __has_include("pearl_coreimage_update.inc")
#include "pearl_coreimage_update.inc"
static int unlink_path(const char *,vnode_t);

/* Republish the exact installed bytes through a fresh executable vnode.
 * VNOP_EXCHANGE retains code-signature state associated with an old vnode.
 * Stage/backup/marker are private, fixed names; unknown files are refused. */
__attribute__((unused)) static int publish_coreimage_fresh(const struct pearl_gpu_asset *original,const struct pearl_gpu_asset *updated,const char *path)
{
    static const char directory[]="/System/Library/Extensions/PearlMetal.bundle";
    static const char stage_path[]="/System/Library/Extensions/PearlMetal.bundle/PearlMetal.pearl-coreimage-v8-stage";
    static const char backup_path[]="/System/Library/Extensions/PearlMetal.bundle/PearlMetal.pearl-coreimage-v8-original";
    static const char marker_path[]="/System/Library/Extensions/PearlMetal.bundle/.pearl-coreimage-v8-active";
    if(!original||!updated||!path||strcmp(path,"/System/Library/Extensions/PearlMetal.bundle/PearlMetal")||
       !original->raw_bytes||original->raw_bytes>32U*1024U*1024U||
       !updated->raw_bytes||updated->raw_bytes>32U*1024U*1024U)return EINVAL;
    unsigned char *fresh=(unsigned char *)kalloc_data(updated->raw_bytes,Z_WAITOK),
        *old=(unsigned char *)kalloc_data(original->raw_bytes,Z_WAITOK),digest[32];
    int error=fresh&&old?decode_asset(updated,fresh):ENOMEM;
    if(!error)error=decode_asset(original,old);
    struct pearl_gpu_asset final=*updated,stage=*updated,backup=*original;
    final.path=path;stage.path=stage_path;backup.path=backup_path;
    struct pearl_gpu_asset marker={marker_path,NULL,0,32,0600};
    vfs_context_t ctx=vfs_context_current();
    vnode_t parent=NULL,target=NULL,staged=NULL,existing=NULL,check=NULL;
    int moved=0,target_new=0;
    if(!error){struct pearl_sha256 hash;pearl_sha256_init(&hash);
        pearl_sha256_update(&hash,fresh,updated->raw_bytes);pearl_sha256_final(&hash,digest);}
    if(!error)error=vnode_lookup(directory,VNODE_LOOKUP_NOFOLLOW,&parent,ctx);
    if(!error){struct vnode_attr va;VATTR_INIT(&va);
        VATTR_WANTED(&va,va_uid);VATTR_WANTED(&va,va_gid);VATTR_WANTED(&va,va_mode);
        error=vnode_getattr(parent,&va,ctx);
        if(!error&&(vnode_vtype(parent)!=VDIR||va.va_uid||va.va_gid||(va.va_mode&07777)!=0755))error=EEXIST;}
    if(!error)error=vnode_open(path,FREAD|O_NOFOLLOW,0,0,&target,ctx);
    if(!error){target_new=!check_asset_file(target,&final,fresh);
        if(!target_new)error=check_asset_file(target,original,old);}
    if(!error){int found=vnode_open(marker_path,FREAD|O_NOFOLLOW,0,0,&existing,ctx);
        if(!found){error=target_new?check_asset_file(existing,&marker,digest):EEXIST;
            int closed=vnode_close(existing,FREAD|O_NOFOLLOW,ctx);if(!error)error=closed;existing=NULL;
            if(!error)goto out;}
        else if(found!=ENOENT)error=found;}
    if(!error)error=install_file(&backup,old);
    if(!error)error=VNOP_FSYNC(parent,MNT_WAIT,ctx); /* backup durable before replacing a name */
    if(!error){int found=vnode_open(stage_path,FREAD|O_NOFOLLOW,0,0,&existing,ctx);
        if(!found){error=existing==target?EEXIST:check_asset_file(existing,&stage,fresh);
            if(!error)error=unlink_path(stage_path,existing);
            int closed=vnode_close(existing,FREAD|O_NOFOLLOW,ctx);if(!error)error=closed;existing=NULL;}
        else if(found!=ENOENT)error=found;}
    if(!error)error=create_fresh_file(&stage,fresh,&staged);
    if(!error)error=check_asset_file(staged,&stage,fresh);
    if(!error&&(staged==target||vnode_mount(staged)!=vnode_mount(target)))error=EXDEV;
    if(!error)error=vnode_lookup(path,VNODE_LOOKUP_NOFOLLOW,&check,ctx);
    if(!error&&check!=target)error=EEXIST;
    if(check){vnode_put(check);check=NULL;}
    if(!error){
        char from[]="PearlMetal.pearl-coreimage-v8-stage",to[]="PearlMetal";
        struct componentname fcn,tcn;memset(&fcn,0,sizeof(fcn));memset(&tcn,0,sizeof(tcn));
        fcn.cn_nameiop=DELETE;tcn.cn_nameiop=RENAME;fcn.cn_flags=tcn.cn_flags=ISLASTCN;
        fcn.cn_nameptr=fcn.cn_pnbuf=from;tcn.cn_nameptr=tcn.cn_pnbuf=to;
        fcn.cn_namelen=(int)strlen(from);fcn.cn_pnlen=fcn.cn_namelen+1;
        tcn.cn_namelen=(int)strlen(to);tcn.cn_pnlen=tcn.cn_namelen+1;
        error=VNOP_RENAME(parent,staged,&fcn,parent,target,&tcn,ctx);
        if(!error){moved=1;vnode_update_identity(staged,parent,to,tcn.cn_namelen,0,VNODE_UPDATE_NAME|VNODE_UPDATE_PARENT);
            cache_purge_negatives(parent);error=VNOP_FSYNC(parent,MNT_WAIT,ctx);}
    }
    if(!error)error=vnode_open(path,FREAD|O_NOFOLLOW,0,0,&check,ctx);
    if(!error&&check!=staged)error=EEXIST;
    if(!error)error=check_asset_file(check,&final,fresh);
    if(check){int closed=vnode_close(check,FREAD|O_NOFOLLOW,ctx);if(!error)error=closed;check=NULL;}
    if(!error)error=install_file(&marker,digest);
    if(!error)error=VNOP_FSYNC(parent,MNT_WAIT,ctx);
out:
    if(staged){
        /* Before rename only this invocation's newly created stage may be
         * removed. After rename the verified new bytes and original backup
         * remain even if syncing/marking failed; the next boot can retry. */
        if(error&&!moved)(void)unlink_path(stage_path,staged);
        int closed=vnode_close(staged,FREAD|FWRITE|O_CREAT|O_EXCL|O_NOFOLLOW,ctx);if(!error)error=closed;
    }
    if(target){int closed=vnode_close(target,FREAD|O_NOFOLLOW,ctx);if(!error)error=closed;}
    if(parent)vnode_put(parent);
    if(fresh)kfree_data(fresh,updated->raw_bytes);
    if(old)kfree_data(old,original->raw_bytes);
    return error;
}
/* Direct, verified replacement for the pinned CoreImage plugin.  The old
 * publisher required the target to byte-match a specific predecessor; the
 * device can legitimately carry V6a/V6b/V6c, so that check became a bring-up
 * dead end.  The update bytes are still decoded, written to a fresh v8 stage
 * vnode, renamed over the target and re-read/verified before success. */
static int publish_coreimage_replace(const struct pearl_gpu_asset *updated,const char *path)
{
    static const char directory[]="/System/Library/Extensions/PearlMetal.bundle";
    static const char stage_path[]="/System/Library/Extensions/PearlMetal.bundle/PearlMetal.pearl-coreimage-v8-stage";
    if(!updated||!path||strcmp(path,"/System/Library/Extensions/PearlMetal.bundle/PearlMetal")||
       !updated->raw_bytes||updated->raw_bytes>32U*1024U*1024U)return EINVAL;
    unsigned char *fresh=(unsigned char *)kalloc_data(updated->raw_bytes,Z_WAITOK);
    if(!fresh)return ENOMEM;
    int error=decode_asset(updated,fresh);
    vfs_context_t ctx=vfs_context_current();
    vnode_t parent=NULL,target=NULL,staged=NULL,existing=NULL,check=NULL;
    struct pearl_gpu_asset stage=*updated;stage.path=stage_path;
    int moved=0;
    if(!error)error=vnode_lookup(directory,VNODE_LOOKUP_NOFOLLOW,&parent,ctx);
    if(!error)error=vnode_open(path,FREAD|O_NOFOLLOW,0,0,&target,ctx);
    if(!error){
        struct vnode_attr va;VATTR_INIT(&va);
        VATTR_WANTED(&va,va_data_size);VATTR_WANTED(&va,va_mode);
        error=vnode_getattr(target,&va,ctx);
        if(!error){
            printf("PearlCoreImage: current plugin bytes=%lld mode=%o\n",
                (long long)va.va_data_size,(unsigned)(va.va_mode&07777));
            if(!check_asset_file(target,updated,fresh)){error=0;goto out;}
        }
    }
    if(!error){int found=vnode_open(stage_path,FREAD|O_NOFOLLOW,0,0,&existing,ctx);
        if(!found){error=unlink_path(stage_path,existing);
            int closed=vnode_close(existing,FREAD|O_NOFOLLOW,ctx);if(!error)error=closed;existing=NULL;}
        else if(found!=ENOENT)error=found;}
    if(!error)error=create_fresh_file(&stage,fresh,&staged);
    if(!error)error=check_asset_file(staged,&stage,fresh);
    if(!error&&(staged==target||vnode_mount(staged)!=vnode_mount(target)))error=EXDEV;
    if(!error)error=vnode_lookup(path,VNODE_LOOKUP_NOFOLLOW,&check,ctx);
    if(!error&&check!=target)error=EEXIST;
    if(check){vnode_put(check);check=NULL;}
    if(!error){
        char from[]="PearlMetal.pearl-coreimage-v8-stage",to[]="PearlMetal";
        struct componentname fcn,tcn;memset(&fcn,0,sizeof(fcn));memset(&tcn,0,sizeof(tcn));
        fcn.cn_nameiop=DELETE;tcn.cn_nameiop=RENAME;fcn.cn_flags=tcn.cn_flags=ISLASTCN;
        fcn.cn_nameptr=fcn.cn_pnbuf=from;tcn.cn_nameptr=tcn.cn_pnbuf=to;
        fcn.cn_namelen=(int)strlen(from);fcn.cn_pnlen=fcn.cn_namelen+1;
        tcn.cn_namelen=(int)strlen(to);tcn.cn_pnlen=tcn.cn_namelen+1;
        error=VNOP_RENAME(parent,staged,&fcn,parent,target,&tcn,ctx);
        if(!error){moved=1;vnode_update_identity(staged,parent,to,tcn.cn_namelen,0,VNODE_UPDATE_NAME|VNODE_UPDATE_PARENT);
            cache_purge_negatives(parent);error=VNOP_FSYNC(parent,MNT_WAIT,ctx);}
    }
    if(!error)error=vnode_open(path,FREAD|O_NOFOLLOW,0,0,&check,ctx);
    if(!error)error=check_asset_file(check,updated,fresh);
    if(check){int closed=vnode_close(check,FREAD|O_NOFOLLOW,ctx);if(!error)error=closed;check=NULL;}
out:
    if(staged){
        if(error&&!moved)(void)unlink_path(stage_path,staged);
        int closed=vnode_close(staged,FREAD|FWRITE|O_CREAT|O_EXCL|O_NOFOLLOW,ctx);if(!error)error=closed;
    }
    if(target){int closed=vnode_close(target,FREAD|O_NOFOLLOW,ctx);if(!error)error=closed;}
    if(parent)vnode_put(parent);
    if(fresh)kfree_data(fresh,updated->raw_bytes);
    return error;
}
static void install_coreimage_update(void)
{
    (void)coreimage_original_digest;
    int error=publish_coreimage_replace(&coreimage_update,coreimage_update.path);
    printf("PearlCoreImage: direct executable publish error=%d\n",error);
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

/* The restored original poster programs can carry group/other write bits.
 * Repair metadata only for the exact captured 20H392 code, before launchd;
 * preserve file contents, owner, gid and all signature/page validation. */
static void repair_wallpaper_executable_modes(void)
{
    static const struct {
        const char *path;
        uint64_t bytes;
        unsigned char digest[32];
    } programs[] = {
        { "/Applications/PosterBoard.app/PosterBoard", 119520,
          {0x64,0x46,0x56,0xcf,0x6f,0x6d,0xa0,0x7d,0xc8,0xa4,0x2b,0x49,0xf9,0x5b,0x18,0x8a,
           0xa1,0x97,0x3a,0x7d,0x5a,0x1f,0xd1,0x2f,0x5c,0x1e,0x8d,0x40,0xce,0xa3,0x15,0xbe} },
        { "/Applications/PaperBoard.app/PaperBoard", 110432,
          {0xd1,0xda,0xcb,0x55,0xf0,0xc8,0xa8,0x81,0x01,0x1c,0xcf,0xf8,0x5c,0xce,0x00,0x36,
           0xe5,0x81,0xf9,0xc0,0xfd,0xa8,0x1d,0x59,0xcc,0x58,0x0f,0x45,0xbe,0xc9,0x36,0x05} },
    };
    vfs_context_t ctx = vfs_context_current();
    for (unsigned i=0; i<sizeof(programs)/sizeof(programs[0]); ++i) {
        vnode_t vp = NULL;
        struct vnode_attr attrs;
        unsigned before = 0;
        int changed = 0;
        int error = vnode_open(programs[i].path,FREAD|O_NOFOLLOW,0,0,&vp,ctx);
        if (!error && (vnode_vtype(vp)!=VREG || !vnode_mount(vp) ||
            !(vfs_flags(vnode_mount(vp))&MNT_ROOTFS))) error=EEXIST;
        VATTR_INIT(&attrs);VATTR_WANTED(&attrs,va_uid);VATTR_WANTED(&attrs,va_mode);
        VATTR_WANTED(&attrs,va_data_size);
        if (!error) error=vnode_getattr(vp,&attrs,ctx);
        if (!error && (!VATTR_IS_SUPPORTED(&attrs,va_uid) ||
            !VATTR_IS_SUPPORTED(&attrs,va_mode) || !VATTR_IS_SUPPORTED(&attrs,va_data_size) ||
            attrs.va_uid!=0 || attrs.va_data_size!=(off_t)programs[i].bytes)) error=EEXIST;
        if (!error) before=attrs.va_mode&07777;
        if (!error && (before&022)) {
            unsigned char digest[32];
            error=pearl_sha256_file(vp,programs[i].bytes,digest);
            if (!error && memcmp(digest,programs[i].digest,sizeof(digest))) error=EEXIST;
            if (!error) {
                VATTR_INIT(&attrs);VATTR_SET(&attrs,va_mode,0755);
                error=vnode_setattr(vp,&attrs,ctx);
                if (!error) changed=1;
            }
            if (!error) {
                VATTR_INIT(&attrs);VATTR_WANTED(&attrs,va_mode);
                error=vnode_getattr(vp,&attrs,ctx);
                if (!error && (!VATTR_IS_SUPPORTED(&attrs,va_mode) ||
                    (attrs.va_mode&07777)!=0755)) error=EIO;
            }
            if (!error) error=VNOP_FSYNC(vp,MNT_WAIT,ctx);
        }
        if (vp) {int e=vnode_close(vp,FREAD|O_NOFOLLOW,ctx);if(!error)error=e;}
        printf("PearlWallpaper: executable metadata %s mode=%o changed=%d error=%d\n",
            programs[i].path,before,changed,error);
    }
}

static void install_wallpaper_media(void)
{
    int error = ensure_directory_path("/usr/lib/pearl");
    unsigned char *binary = error ? NULL : kalloc_data(wallpaper_media_binary.raw_bytes, Z_WAITOK);
    if (!error) error = binary ? decode_asset(&wallpaper_media_binary, binary) : ENOMEM;
    if (!error) error = install_file(&wallpaper_media_binary, binary);
    /* A previous boot installed an older signed diagnostic at this exact path.
     * Replace only that existing project-owned file; a missing file is still
     * created by install_file() and an unrelated mismatch is not overwritten.
     * A directory-creation EEXIST leaves binary NULL; never force-write that. */
    if (error == EEXIST && binary) error = force_write_file(&wallpaper_media_binary, binary);
    if (!error) {
        error = activate_cache(&wallpaper_media_cache_original, &wallpaper_media_cache_update);
#if defined(PEARL_WALLPAPER_MEDIA_FALLBACK)
        if (error == EEXIST)
            error = activate_cache(&wallpaper_media_cache_fallback, &wallpaper_media_cache_update);
#endif
    }
    if (binary) kfree_data(binary, wallpaper_media_binary.raw_bytes);
    printf("PearlWallpaper: signed diagnostics asset=%s activation error=%d (loader marker required)\n",
        wallpaper_media_binary.path, error);
}
#endif

#if __has_include("pearl_wallpaper_diag.inc")
#include "pearl_wallpaper_diag.inc"

/* CoreServices 16.7.16 crashes lsd when a framework-refresh block is nil.
 * Install the tiny nil-guard dylib at the path the dyld policy injects into
 * lsd; the dylib patches the one instruction and otherwise does nothing. */
static void install_wallpaper_diag(void)
{
    int error = ensure_directory_path("/usr/lib/pearl");
    unsigned char *binary = error ? NULL : kalloc_data(wallpaper_diag_binary.raw_bytes, Z_WAITOK);

    if (!error) error = binary ? decode_asset(&wallpaper_diag_binary, binary) : ENOMEM;
    if (!error) error = install_file(&wallpaper_diag_binary, binary);
    if (error == EEXIST && binary) error = force_write_file(&wallpaper_diag_binary, binary);
    if (binary) kfree_data(binary, wallpaper_diag_binary.raw_bytes);
    printf("PearlLSD: nil-refresh guard activation error=%d\n", error);
}
#endif

#if __has_include("pearl_wallpaper_collection.inc")
#include "pearl_wallpaper_collection.inc"

/* The iPhone15,3 default references collection
 * 1E9A5729-76BD-4BA4-935C-36DCA70323B0 / wallpaper 7600, which the captured
 * root does not contain.  Install a PNG overlay of the existing iOS 16
 * layered wallpaper under that identity so PosterBoard does not need the
 * missing HEVC decoder for its default image. */
static void install_wallpaper_collection(void)
{
    const struct pearl_gpu_asset *assets = NULL;
    unsigned count = pearl_wallpaper_collection(&assets);
    int error = count && assets ? 0 : ENOENT;
    for (unsigned i = 0; i < count && !error; ++i)
        if (assets[i].mode == 0755)
            error = ensure_directory_path(assets[i].path);
    for (unsigned i = 0; i < count && !error; ++i) {
        if (assets[i].mode == 0755)
            continue;
        unsigned char *raw = kalloc_data(assets[i].raw_bytes, Z_WAITOK);
        error = raw ? decode_asset(&assets[i], raw) : ENOMEM;
        if (!error) error = install_file(&assets[i], raw);
        if (raw) kfree_data(raw, assets[i].raw_bytes);
    }
    printf("PearlWallpaper: collection activation error=%d entries=%u\n", error, count);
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

/* A partial or modified cache makes launchd exit with "No service cache"
 * before userland starts. Restore the captured original bytes in place,
 * preserving the HFS root's root:wheel gid; the signature file stays valid. */
static int restore_launchd_cache(const struct pearl_gpu_asset *a, const unsigned char *data)
{
    vfs_context_t ctx = vfs_context_current();
    vnode_t vp = NULL;
    int flags = FREAD | FWRITE | O_NOFOLLOW;
    int error = vnode_open(a->path, flags, 0, 0, &vp, ctx);
    if (error == ENOENT) return install_file(a, data);
    if (error) return error;
    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_gid);
    VATTR_WANTED(&va, va_mode);
    VATTR_WANTED(&va, va_data_size);
    int gid = 0;
    if (!vnode_getattr(vp, &va, ctx) && vnode_vtype(vp) == VREG) {
        gid = va.va_gid;
        if ((va.va_mode & 07777) == a->mode &&
            va.va_data_size == (off_t)a->raw_bytes &&
            !check_file(vp, data, a->raw_bytes)) {
            int closed = vnode_close(vp, flags, ctx);
            return closed;
        }
    }
    printf("YukinoXNU: launchd cache repair %s bytes=%u gid=%d\n",
        a->path, a->raw_bytes, gid);
    VATTR_INIT(&va); VATTR_SET(&va, va_data_size, 0);
    error = vnode_setattr(vp, &va, ctx);
    int resid = 0;
    if (!error) error = vn_rdwr(UIO_WRITE, vp, (caddr_t)data, a->raw_bytes, 0,
        UIO_SYSSPACE, IO_NOAUTH | IO_SYNC, vfs_context_ucred(ctx), &resid, current_proc());
    if (!error && resid) error = EIO;
    VATTR_INIT(&va); VATTR_SET(&va, va_uid, 0); VATTR_SET(&va, va_gid, gid);
    VATTR_SET(&va, va_mode, (mode_t)a->mode);
    if (!error) error = vnode_setattr(vp, &va, ctx);
    if (!error) error = VNOP_FSYNC(vp, MNT_WAIT, ctx);
    int closed = vnode_close(vp, flags, ctx);
    if (!error) error = closed;
    return error;
}

/* Check one retained original daemon and rename it over the script target. */
static int restore_peakpowermanagerd_from(const char *path, const char *backup)
{
    vfs_context_t ctx = vfs_context_current();
    vnode_t bp = NULL;
    if (vnode_lookup(backup, 0, &bp, ctx)) return 0;
    struct vnode_attr bva;
    VATTR_INIT(&bva);
    VATTR_WANTED(&bva, va_data_size);
    int valid = !vnode_getattr(bp, &bva, ctx) && vnode_vtype(bp) == VREG &&
        bva.va_data_size > 4096;
    vnode_put(bp);
    if (!valid) return 0;
    int restored = remove_file_path(path);
    if (!restored) restored = rename_same_dir(backup, "peakpowermanagerd");
    printf("YukinoXNU: peakpowermanagerd restore %s error=%d\n", backup, restored);
    return 1;
}

/* A temporary LS diagnostic replaced this daemon with a shell script. Restore
 * the original binary retained as .orig or .keep before launchd starts. */
static void restore_peakpowermanagerd(void)
{
    static const char path[] = "/usr/libexec/peakpowermanagerd";
    vfs_context_t ctx = vfs_context_current();
    vnode_t vp = NULL;
    int error = vnode_lookup(path, 0, &vp, ctx);
    if (error) return;
    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_data_size);
    error = vnode_getattr(vp, &va, ctx);
    int script = 0;
    if (!error && vnode_vtype(vp) == VREG && va.va_data_size < 4096) {
        unsigned char magic[2] = {0};
        int resid = 0;
        error = vn_rdwr(UIO_READ, vp, (caddr_t)magic, sizeof(magic), 0,
            UIO_SYSSPACE, IO_NOAUTH, vfs_context_ucred(ctx), &resid, current_proc());
        script = !error && !resid && magic[0] == '#' && magic[1] == '!';
    }
    vnode_put(vp);
    if (!script) return;
    if (restore_peakpowermanagerd_from(path, "/usr/libexec/peakpowermanagerd.orig"))
        return;
    (void)restore_peakpowermanagerd_from(path, "/usr/libexec/peakpowermanagerd.keep");
}

/* WallpaperKit falls back to Collections.plist when its idiom-specific lookup
 * misses; the stock root only ships Collections~iphone.plist. Supply the
 * missing fallback as an exact copy, never replacing an existing file. */
static void install_wallpaper_collections(void)
{
    static const char source[] = "/Library/Wallpaper/Collections/Collections~iphone.plist";
    static const char target[] = "/Library/Wallpaper/Collections/Collections.plist";
    vfs_context_t ctx = vfs_context_current();
    vnode_t vp = NULL;
    if (!vnode_lookup(target, 0, &vp, ctx)) {
        vnode_put(vp);
        return;
    }
    if (vnode_lookup(source, 0, &vp, ctx))
        return;
    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_data_size);
    int error = vnode_getattr(vp, &va, ctx);
    if (error || vnode_vtype(vp) != VREG || va.va_data_size <= 0 ||
        va.va_data_size > (off_t)(64 * 1024)) {
        vnode_put(vp);
        return;
    }
    unsigned bytes = (unsigned)va.va_data_size;
    unsigned char *data = kalloc_data(bytes, Z_WAITOK);
    int resid = 0;
    error = data ? 0 : ENOMEM;
    if (!error) error = vn_rdwr(UIO_READ, vp, (caddr_t)data, bytes, 0,
        UIO_SYSSPACE, IO_NOAUTH, vfs_context_ucred(ctx), &resid, current_proc());
    vnode_put(vp);
    if (!error && resid) error = EIO;
    if (!error) {
        struct pearl_gpu_asset asset = {target, NULL, 0, bytes, 0644};
        error = install_file(&asset, data);
        if (error == EEXIST) error = 0;
    }
    if (data) kfree_data(data, bytes);
    printf("YukinoXNU: wallpaper Collections.plist error=%d bytes=%u\n", error, bytes);
}

/* This HFS root has no /System/Library/xpc/launchd.plist, so launchd exits
 * before starting userland. Install the known-good original cache when the
 * path is absent and restore it when an interrupted write left bad bytes. */
static void install_launchd_cache(void)
{
    static const char path[] = "/System/Library/xpc/launchd.plist";
    const struct pearl_gpu_asset *assets = NULL;
    unsigned count = pearl_launchd_cache(&assets);
    if (count != 1 || !assets) {
        printf("YukinoXNU: launchd cache asset unavailable count=%u\n", count);
        return;
    }
    const struct pearl_gpu_asset *a = &assets[0];
    if (!a->path || strcmp(a->path, path) || !a->compressed ||
        !a->compressed_bytes || a->compressed_bytes > 8U * 1024U * 1024U ||
        !a->raw_bytes || a->raw_bytes > 16U * 1024U * 1024U || a->mode != 0644U) {
        printf("YukinoXNU: launchd cache descriptor rejected\n");
        return;
    }
    unsigned char *raw = kalloc_data(a->raw_bytes, Z_WAITOK);
    int error = raw ? decode_asset(a, raw) : ENOMEM;
    if (!error) error = restore_launchd_cache(a, raw);
    if (raw) kfree_data(raw, a->raw_bytes);
    printf("YukinoXNU: launchd cache install %s bytes=%u error=%d\n",
        a->path, a->raw_bytes, error);
}

/* The fresh 264G HFSX root has no PearlMetal.bundle directory. Create
 * the fixed directory (and its parent) before the plugin files are staged. */
static int ensure_directory_path(const char *path)
{
    vfs_context_t ctx = vfs_context_current();
    vnode_t vp = NULL;
    if (!vnode_lookup(path, 0, &vp, ctx)) {
        int type = vnode_vtype(vp);
        if (type == VDIR) {
            vnode_put(vp);
            return 0;
        }
        struct vnode_attr va;
        VATTR_INIT(&va);
        VATTR_WANTED(&va, va_data_size);
        off_t bytes = -1;
        if (!vnode_getattr(vp, &va, ctx))
            bytes = va.va_data_size;
        vnode_put(vp);
        /* A previous kernel called VNOP_MKDIR without va_type. HFS then
         * defaulted to VREG and left a zero-length file at this path. */
        if (type == VREG && bytes == 0) {
            int removed = remove_file_path(path);
            printf("YukinoXNU: Metal bundle misplaced file removal error=%d\n",
                removed);
            if (removed)
                return removed;
        } else {
            return ENOTDIR;
        }
    }
    const char *slash = strrchr(path, '/');
    if (!slash || !slash[1]) return EINVAL;
    char parent_path[256];
    size_t length = (size_t)(slash - path);
    if (length == 0) {
        parent_path[0] = '/';
        parent_path[1] = 0;
    } else {
        if (length >= sizeof(parent_path)) return ENAMETOOLONG;
        memcpy(parent_path, path, length);
        parent_path[length] = 0;
    }
    vnode_t parent = NULL;
    int error = vnode_lookup(parent_path, 0, &parent, ctx);
    if (error) return error;
    struct componentname cn;
    memset(&cn, 0, sizeof(cn));
    cn.cn_nameiop = CREATE;
    cn.cn_flags = ISLASTCN;
    cn.cn_nameptr = cn.cn_pnbuf = __DECONST(char *, slash + 1);
    cn.cn_namelen = (int)strlen(slash + 1);
    cn.cn_pnlen = cn.cn_namelen + 1;
    struct vnode_attr va;
    VATTR_INIT(&va);
    /* HFS hfs_makenode() uses va_type to choose the catalog record type.
     * Without this, VNON is converted to VREG and mkdir creates a file. */
    VATTR_SET(&va, va_type, VDIR);
    VATTR_SET(&va, va_mode, 0755);
    VATTR_SET(&va, va_uid, 0);
    VATTR_SET(&va, va_gid, 0);
    vnode_t created = NULL;
    error = VNOP_MKDIR(parent, &created, &cn, &va, ctx);
    if (!error && (!created || vnode_vtype(created) != VDIR))
        error = ENOTDIR;
    if (!error) {
        cache_purge_negatives(parent);
        (void)VNOP_FSYNC(parent, MNT_WAIT, ctx);
    }
    printf("YukinoXNU: Metal bundle directory created type=%d error=%d\n",
        created ? vnode_vtype(created) : -1, error);
    if (created) vnode_put(created);
    vnode_put(parent);
    return error;
}

/* Replace an executable through a fresh vnode. The old file is renamed to a
 * private backup first; if the stage rename fails, the backup goes back. This
 * avoids both the old code-signature vnode and a window with no plugin. */
static int replace_fresh_executable(const struct pearl_gpu_asset *a,
    const char *stage_path, const char *backup_path)
{
    vfs_context_t ctx = vfs_context_current();
    vnode_t target = NULL;
    unsigned char *raw = kalloc_data(a->raw_bytes, Z_WAITOK);
    int error = raw ? decode_asset(a, raw) : ENOMEM;
    struct pearl_gpu_asset staged = *a;
    if (!error) {
        staged.path = stage_path;
        (void)remove_file_path(stage_path);
        error = install_file(&staged, raw);
    }
    if (error) goto out;
    int opened = vnode_open(a->path, FREAD | O_NOFOLLOW, 0, 0, &target, ctx);
    if (opened == ENOENT) {
        error = install_file(a, raw);
        if (!error) (void)remove_file_path(stage_path);
        goto out;
    }
    if (opened) { error = opened; goto out; }
    error = check_asset_file(target, a, raw);
    if (!error) { (void)remove_file_path(stage_path); goto out; }
    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_data_size);
    VATTR_WANTED(&va, va_uid);
    VATTR_WANTED(&va, va_gid);
    VATTR_WANTED(&va, va_mode);
    error = vnode_getattr(target, &va, ctx);
    if (!error && (vnode_vtype(target) != VREG || va.va_uid != 0 ||
        va.va_gid != 0 || (va.va_mode & 07777) != a->mode)) error = EEXIST;
    if (error) goto out;
    {
        int closed = vnode_close(target, FREAD | O_NOFOLLOW, ctx);
        target = NULL;
        if (closed) { error = closed; goto out; }
    }
    const char *slash = strrchr(a->path, '/');
    const char *bslash = strrchr(backup_path, '/');
    if (!slash || !bslash || !slash[1] || !bslash[1]) { error = EINVAL; goto out; }
    (void)remove_file_path(backup_path);
    error = rename_same_dir(a->path, bslash + 1);
    if (error) goto out;
    error = rename_same_dir(stage_path, slash + 1);
    if (error) {
        (void)rename_same_dir(backup_path, slash + 1);
        goto out;
    }
    (void)remove_file_path(backup_path);
    {
        vnode_t check = NULL;
        error = vnode_open(a->path, FREAD | O_NOFOLLOW, 0, 0, &check, ctx);
        if (!error) error = check_asset_file(check, a, raw);
        if (check) {
            int closed = vnode_close(check, FREAD | O_NOFOLLOW, ctx);
            if (!error) error = closed;
        }
    }
out:
    if (target) (void)vnode_close(target, FREAD | O_NOFOLLOW, ctx);
    if (raw) kfree_data(raw, a->raw_bytes);
    return error;
}

/* The Metal plugin is installed directly by the kernel. The old launchd
 * route is not used: the GPU test job is not in this root's launchd cache,
 * and a missing cache rewrite must not leave an old plugin in place. */
static void install_metal_bundle(void)
{
    static const char *const paths[2] = {
        "/System/Library/Extensions/PearlMetal.bundle/PearlMetal",
        "/System/Library/Extensions/PearlMetal.bundle/Info.plist"
    };
    int directory_error = ensure_directory_path("/System/Library/Extensions");
    if (!directory_error) directory_error = ensure_directory_path("/System/Library/Extensions/PearlMetal.bundle");
    printf("YukinoXNU: Metal bundle directory error=%d\n", directory_error);
    if (directory_error) return;
    const struct pearl_gpu_asset *assets = NULL;
    unsigned count = pearl_metal_bundle(&assets);
    if (count != 2 || !assets) {
        printf("YukinoXNU: Metal bundle assets unavailable count=%u\n", count);
        return;
    }
    for (unsigned i = 0; i < count; ++i) {
        const struct pearl_gpu_asset *a = &assets[i];
        if (!a->path || strcmp(a->path, paths[i]) || !a->compressed ||
            !a->compressed_bytes || a->compressed_bytes > 16U * 1024U * 1024U ||
            !a->raw_bytes || a->raw_bytes > 32U * 1024U * 1024U ||
            a->mode != (i == 0 ? 0755U : 0644U)) {
            printf("YukinoXNU: Metal bundle descriptor rejected index=%u\n", i);
            return;
        }
    }
    for (unsigned i = 0; i < count; ++i) {
        const struct pearl_gpu_asset *a = &assets[i];
        int error;
        if (i == 0) {
            error = replace_fresh_executable(a,
                "/System/Library/Extensions/PearlMetal.bundle/PearlMetal.pearl-kernel-stage",
                "/System/Library/Extensions/PearlMetal.bundle/PearlMetal.pearl-kernel-backup");
        } else {
            unsigned char *raw = kalloc_data(a->raw_bytes, Z_WAITOK);
            error = raw ? decode_asset(a, raw) : ENOMEM;
            if (!error) error = install_file(a, raw);
            if (error == EEXIST) error = force_write_file(a, raw);
            if (raw) kfree_data(raw, a->raw_bytes);
        }
        printf("YukinoXNU: Metal bundle install %s bytes=%u error=%d\n",
            a->path, a->raw_bytes, error);
        if (error) return;
    }
}

void pearl_gpu_install(void)
{
    int prebuilt = 0;
    PE_parse_boot_argn("yukino-hfsx-gpu", &prebuilt, sizeof(prebuilt));
    if (prebuilt == 1) {
        vnode_t marker = NULL;
        vfs_context_t ctx = vfs_context_current();
        int error = vnode_lookup("/private/etc/pearl-hfsx-gpu-v1", VNODE_LOOKUP_NOFOLLOW,
            &marker, ctx);
        if (!error) {
            struct vnode_attr attrs;
            VATTR_INIT(&attrs);
            VATTR_WANTED(&attrs, va_uid);
            VATTR_WANTED(&attrs, va_mode);
            error = vnode_getattr(marker, &attrs, ctx);
            prebuilt = !error && vnode_vtype(marker) == VREG &&
                VATTR_IS_SUPPORTED(&attrs, va_uid) && VATTR_IS_SUPPORTED(&attrs, va_mode) &&
                attrs.va_uid == 0 && (attrs.va_mode & 07777) == 0644;
            vnode_put(marker);
            if (prebuilt) {
                printf("YukinoXNU: using image-built HFSX Metal/PanVK runtime\n");
                return;
            }
        }
        printf("YukinoXNU: HFSX GPU marker missing or invalid; using legacy installer\n");
    }
    int enabled = 0, writable = 0, probe = 0, replace = 0, portrait_off = 0, libs_only = 0;
    PE_parse_boot_argn("mali-test", &enabled, sizeof(enabled));
    PE_parse_boot_argn("mali-libs", &libs_only, sizeof(libs_only));
    PE_parse_boot_argn("yukino-root-rw", &writable, sizeof(writable));
    PE_parse_boot_argn("yukino-gpu-probe", &probe, sizeof(probe));
    PE_parse_boot_argn("yukino-metal-replace", &replace, sizeof(replace));
    PE_parse_boot_argn("ymr", &replace, sizeof(replace));
    PE_parse_boot_argn("portrait-off", &portrait_off, sizeof(portrait_off));
    if (writable == 1) {
        restore_peakpowermanagerd();
        install_wallpaper_collections();
        install_launchd_cache();
#if __has_include("pearl_lsdb_restore.inc")
        restore_lsdb_asset();
#endif
    }
    if (writable == 1 && probe == 9) install_metal_bundle();
    if (writable == 1 && portrait_off == 1) disable_portrait_filters();
#if __has_include("pearl_statusbar_update.inc")
    if (writable == 1) install_statusbar_update();
#endif
#if __has_include("pearl_wallpaper_update.inc")
    if (writable == 1) install_wallpaper_update();
#endif
#if __has_include("pearl_wallpaper_metal.inc")
    if (writable == 1) install_wallpaper_metal();
#endif
#if __has_include("pearl_coreimage_update.inc")
    if (writable == 1) install_coreimage_update();
#endif
#if __has_include("pearl_wallpaper_limits.inc")
    if (writable == 1) install_wallpaper_limits();
#endif
#if __has_include("pearl_wallpaper_media.inc")
    if (writable == 1) {
        repair_wallpaper_executable_modes();
        install_wallpaper_media();
    }
#endif
#if __has_include("pearl_wallpaper_diag.inc")
    if (writable == 1) install_wallpaper_diag();
#endif
#if __has_include("pearl_wallpaper_collection.inc")
    if (writable == 1) install_wallpaper_collection();
#endif
#if __has_include("pearl_diag_update.inc")
    if (writable == 1) install_diag();
#endif
    if ((enabled != 1 && libs_only != 1) || writable != 1 || probe != 9) return;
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
    // mali-libs=1 installs only the two runtime libraries, without the
    // gpu-test launch job or a launchd cache rewrite.
    unsigned files = libs_only == 1 ? 2 : (count >= 6 ? 5 : 4);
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
    if (count >= 6 && libs_only != 1) {
        int error = activate_cache(&assets[4], &assets[5]);
        printf("YukinoXNU: GPU userland launchd cache activation error=%d (original backup retained)\n", error);
        if (error) return;
    }
    if (libs_only == 1)
        printf("YukinoXNU: GPU userspace libraries installed; launch job not activated\n");
    else
        printf("YukinoXNU: GPU userland test installed; finite launch job ready\n");
}
