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

static int install_file(const struct pearl_gpu_asset *a, const unsigned char *data)
{
    vfs_context_t ctx = vfs_context_current();
    vnode_t vp = NULL;
    int flags = FREAD | FWRITE | O_CREAT | O_EXCL | O_NOFOLLOW;
    int error = vnode_open(a->path, flags, a->mode, 0, &vp, ctx);
    if (error == EEXIST) {
        flags = FREAD | O_NOFOLLOW;
        error = vnode_open(a->path, flags, 0, 0, &vp, ctx);
        if (error) return error;
        struct vnode_attr va;
        VATTR_INIT(&va);
        VATTR_WANTED(&va, va_data_size);
        VATTR_WANTED(&va, va_uid);
        VATTR_WANTED(&va, va_mode);
        error = vnode_getattr(vp, &va, ctx);
        if (!error && (vnode_vtype(vp) != VREG || va.va_data_size != a->raw_bytes ||
            va.va_uid != 0 || (va.va_mode & 07777) != a->mode)) error = EEXIST;
        unsigned char *check = error ? NULL : kalloc_data(65536, Z_WAITOK);
        if (!error && !check) error = ENOMEM;
        for (unsigned off = 0; !error && off < a->raw_bytes;) {
            unsigned n = a->raw_bytes - off;
            if (n > 65536) n = 65536;
            int resid = 0;
            error = vn_rdwr(UIO_READ, vp, (caddr_t)check, n, off, UIO_SYSSPACE,
                IO_NOAUTH, vfs_context_ucred(ctx), &resid, current_proc());
            if (!error && (resid || memcmp(check, data + off, n))) error = EEXIST;
            off += n;
        }
        if (check) kfree_data(check, 65536);
    } else if (!error) {
        if (vnode_vtype(vp) != VREG) error = EINVAL;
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
        if (!error) error = VNOP_FSYNC(vp, MNT_WAIT, ctx);
    }
    if (vp) {
        int close_error = vnode_close(vp, flags, ctx);
        if (!error) error = close_error;
    }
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
        if (!error && (resid || memcmp(buffer, data + off, n))) error = EEXIST;
        off += n;
    }
    if (buffer) kfree_data(buffer, 65536);
    return error;
}

static int activate_file(const char *path, const struct pearl_gpu_asset *original, const struct pearl_gpu_asset *updated)
{
    vfs_context_t ctx = vfs_context_current();
    vnode_t target = NULL, stage = NULL;
    unsigned char *old = kalloc_data(original->raw_bytes, Z_WAITOK);
    unsigned char *fresh = kalloc_data(updated->raw_bytes, Z_WAITOK);
    int error = old && fresh ? 0 : ENOMEM;
    if (!error) error = decode_asset(original, old);
    if (!error) error = decode_asset(updated, fresh);
    int flags = FREAD | FWRITE | O_NOFOLLOW;
    if (!error) error = vnode_open(path, flags, 0, 0, &target, ctx);
    if (!error) {
        struct vnode_attr va;
        VATTR_INIT(&va);
        VATTR_WANTED(&va, va_mode);
        error = vnode_getattr(target, &va, ctx);
        if (!error && (va.va_mode & 07777) != original->mode) error = EEXIST;
    }
    if (!error && !check_file(target, fresh, updated->raw_bytes)) goto out; // already active
    if (!error) error = check_file(target, old, original->raw_bytes);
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

static int activate_cache(const struct pearl_gpu_asset *original, const struct pearl_gpu_asset *updated)
{
    return activate_file("/System/Library/xpc/launchd.plist", original, updated);
}

static int upgrade_test(const struct pearl_gpu_asset *original, const struct pearl_gpu_asset *updated)
{
    /* Only the bundled, exact previous test is eligible. Preserve it first;
     * an unknown target or conflicting backup/stage is never overwritten. */
    unsigned char *old = kalloc_data(original->raw_bytes, Z_WAITOK);
    int error = old ? decode_asset(original, old) : ENOMEM;
    if (!error) error = install_file(original, old);
    if (old) kfree_data(old, original->raw_bytes);
    struct pearl_gpu_asset stage = *updated;
    stage.path = !strcmp(original->path, "/usr/libexec/gpu-test.pearl-v9-original") ?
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

void pearl_gpu_install(void)
{
    int enabled = 0, writable = 0, probe = 0;
    PE_parse_boot_argn("mali-test", &enabled, sizeof(enabled));
    PE_parse_boot_argn("yukino-root-rw", &writable, sizeof(writable));
    PE_parse_boot_argn("yukino-gpu-probe", &probe, sizeof(probe));
    if (enabled != 1 || writable != 1 || probe != 9) return;
    printf("YukinoXNU: GPU userland installer entered after root mount\n");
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
                        !strcmp(a->path, "/usr/libexec/gpu-test.pearl-v9-original")))) || !a->compressed ||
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
            if (!error) error = install_file(a, raw);
            kfree_data(raw, a->raw_bytes);
            if (error == EEXIST && i == 2 && count >= 7)
                error = upgrade_test(&assets[count - 1], a);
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
