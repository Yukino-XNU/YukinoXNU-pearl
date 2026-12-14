/* SPDX-License-Identifier: MIT */
/*
 * Install PearlAudio.driver on the mounted iOS root before launchd starts
 * mediaserverd (see application/include/lk/pearl_audio_hal.h). Only the
 * Pearl-owned bundle directory is ever written; nothing Apple ships is
 * touched. Every step logs one "YukinoXNU: AUD HAL" line to the ring.
 */
struct nameidata;
#include <libkern/libkern.h>
#include <kern/kalloc.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/proc.h>
#include <sys/vm.h> /* current_proc(), as in pearl_gpu_install.c */
#include <sys/mount.h>
#define KERNEL_MOUNT_NOAUTH 0x01
extern int kernel_mount(const char *, vnode_t, vnode_t, const char *, void *,
                        size_t, int, uint32_t, vfs_context_t);
#include <sys/vnode.h>
#include <sys/vnode_if.h>
#include <sys/uio.h>
#include <lk/pearl_audio_hal.h>

__attribute__((weak)) unsigned
pearl_audio_hal_bundle(const struct pearl_audio_hal_file **files)
{
    *files = NULL;
    return 0;
}

static void name_component(struct componentname *cn, char *name,
                           uint32_t op)
{
    memset(cn, 0, sizeof(*cn));
    cn->cn_nameiop = op;
    cn->cn_flags = ISLASTCN;
    cn->cn_pnbuf = name;
    cn->cn_pnlen = (int)strlen(name) + 1;
    cn->cn_nameptr = name;
    cn->cn_namelen = (int)strlen(name);
}

/* Root-owned directory, mode 0755, no symlink. */
static int check_dir(vnode_t vp)
{
    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_uid);
    VATTR_WANTED(&va, va_mode);
    int error = vnode_getattr(vp, &va, vfs_context_current());
    if (!error && (vnode_vtype(vp) != VDIR || va.va_uid != 0 ||
                   (va.va_mode & 022)))
        error = ENOTDIR;
    return error;
}

static int g_hal_install_rc = -1;
static int g_hal_ramfs_used = 0;
static int g_va_rc = -1;
static int g_va_ramfs_used = 0;

void pearl_audio_hal_status(char *buf, size_t len)
{
    if (!buf || !len)
        return;
    snprintf(buf, len, "hal_rc=%d hal_ramfs=%d va_rc=%d va_ramfs=%d",
             g_hal_install_rc, g_hal_ramfs_used, g_va_rc, g_va_ramfs_used);
}

static int mount_ramfs_over(const char *path)
{
    int error = kernel_mount("ramfs", NULLVP, NULLVP, path,
                             NULL, 0, 0, KERNEL_MOUNT_NOAUTH,
                             vfs_context_kernel());
    printf("YukinoXNU: AUD HAL mount ramfs %s error=%d\n", path, error);
    return error;
}

static int ensure_bundle_dir(vnode_t *out)
{
    vfs_context_t ctx = vfs_context_current();
    vnode_t parent = NULL, dir = NULL;
    char name[] = PEARL_AUDIO_HAL_BUNDLE;
    int error = vnode_lookup(PEARL_AUDIO_HAL_DIR, 0, &parent, ctx);
    if (!error)
        error = check_dir(parent);
    if (!error) {
        error = vnode_lookup(PEARL_AUDIO_HAL_DIR "/" PEARL_AUDIO_HAL_BUNDLE,
                             VNODE_LOOKUP_NOFOLLOW, &dir, ctx);
        if (error == ENOENT) {
            struct componentname cn;
            struct vnode_attr va;
            name_component(&cn, name, CREATE);
            VATTR_INIT(&va);
            VATTR_SET(&va, va_uid, 0);
            VATTR_SET(&va, va_gid, 0);
            VATTR_SET(&va, va_mode, 0755);
            VATTR_SET(&va, va_type, VDIR);
            va.va_vaflags = VA_EXCLUSIVE;
            error = VNOP_MKDIR(parent, &dir, &cn, &va, ctx);
            if (error == ENOTSUP || error == EROFS) {
                /* Read-only APFS rootfs: overlay HAL dir with writable ramfs. */
                vnode_put(parent);
                parent = NULL;
                error = mount_ramfs_over(PEARL_AUDIO_HAL_DIR);
                if (!error) {
                    g_hal_ramfs_used = 1;
                    error = vnode_lookup(PEARL_AUDIO_HAL_DIR, 0, &parent, ctx);
                }
                if (!error)
                    error = check_dir(parent);
                if (!error) {
                    name_component(&cn, name, CREATE);
                    VATTR_INIT(&va);
                    VATTR_SET(&va, va_uid, 0);
                    VATTR_SET(&va, va_gid, 0);
                    VATTR_SET(&va, va_mode, 0755);
                    VATTR_SET(&va, va_type, VDIR);
                    va.va_vaflags = VA_EXCLUSIVE;
                    error = VNOP_MKDIR(parent, &dir, &cn, &va, ctx);
                }
            }
            printf("YukinoXNU: AUD HAL mkdir %s error=%d\n",
                   PEARL_AUDIO_HAL_BUNDLE, error);
            if (!error)
                error = VNOP_FSYNC(parent, MNT_WAIT, ctx);
        }
    }
    if (!error)
        error = check_dir(dir);
    if (parent)
        vnode_put(parent);
    if (error && dir) {
        vnode_put(dir);
        dir = NULL;
    }
    *out = dir;
    return error;
}

/* 0: the file at vp is exactly f; EEXIST: it differs. */
static int same_file(vnode_t vp, const struct pearl_audio_hal_file *f)
{
    vfs_context_t ctx = vfs_context_current();
    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_data_size);
    VATTR_WANTED(&va, va_uid);
    VATTR_WANTED(&va, va_gid);
    VATTR_WANTED(&va, va_mode);
    int error = vnode_getattr(vp, &va, ctx);
    if (error)
        return error;
    if (vnode_vtype(vp) != VREG || va.va_uid != 0 || va.va_gid != 0 ||
        (va.va_mode & 07777) != f->mode || va.va_data_size != f->bytes)
        return EEXIST;
    unsigned char *buffer = kalloc_data(f->bytes, Z_WAITOK);
    if (!buffer)
        return ENOMEM;
    int resid = 0;
    error = vn_rdwr(UIO_READ, vp, (caddr_t)buffer, (int)f->bytes, 0,
                    UIO_SYSSPACE, IO_NOAUTH, vfs_context_ucred(ctx), &resid,
                    current_proc());
    if (!error && (resid || memcmp(buffer, f->data, f->bytes)))
        error = EEXIST;
    kfree_data(buffer, f->bytes);
    return error;
}

static int remove_file(vnode_t dir, vnode_t vp, const char *leaf)
{
    char name[32];
    struct componentname cn;
    if (strlcpy(name, leaf, sizeof(name)) >= sizeof(name))
        return ENAMETOOLONG;
    name_component(&cn, name, DELETE);
    int error = VNOP_REMOVE(dir, vp, &cn, 0, vfs_context_current());
    if (!error)
        error = VNOP_FSYNC(dir, MNT_WAIT, vfs_context_current());
    return error;
}

static int write_new(const char *path, const struct pearl_audio_hal_file *f)
{
    vfs_context_t ctx = vfs_context_current();
    vnode_t vp = NULL;
    int flags = FREAD | FWRITE | O_CREAT | O_EXCL | O_NOFOLLOW;
    int error = vnode_open(path, flags, (int)f->mode, 0, &vp, ctx);
    if (error)
        return error;
    int resid = 0;
    error = vn_rdwr(UIO_WRITE, vp, (caddr_t)f->data, (int)f->bytes, 0,
                    UIO_SYSSPACE, IO_NOAUTH | IO_SYNC, vfs_context_ucred(ctx),
                    &resid, current_proc());
    if (!error && resid)
        error = EIO;
    if (!error) {
        struct vnode_attr va;
        VATTR_INIT(&va);
        VATTR_SET(&va, va_uid, 0);
        VATTR_SET(&va, va_gid, 0);
        VATTR_SET(&va, va_mode, (mode_t)f->mode);
        error = vnode_setattr(vp, &va, ctx);
    }
    if (!error)
        error = same_file(vp, f); /* read back */
    if (!error)
        error = VNOP_FSYNC(vp, MNT_WAIT, ctx);
    int close_error = vnode_close(vp, flags, ctx);
    return error ? error : close_error;
}

/* Returns 0 when the file is in place, and reports what happened. */
static int install_one(vnode_t dir, const struct pearl_audio_hal_file *f,
                       const char **action)
{
    char path[160];
    vfs_context_t ctx = vfs_context_current();
    vnode_t vp = NULL;
    if ((unsigned)snprintf(path, sizeof(path), "%s/%s/%s", PEARL_AUDIO_HAL_DIR,
                           PEARL_AUDIO_HAL_BUNDLE, f->name) >= sizeof(path))
        return ENAMETOOLONG;
    int error = vnode_lookup(path, VNODE_LOOKUP_NOFOLLOW, &vp, ctx);
    if (!error) {
        error = same_file(vp, f);
        if (!error) {
            *action = "kept";
        } else if (error == EEXIST && vnode_vtype(vp) == VREG) {
            error = remove_file(dir, vp, f->name);
            *action = "replaced";
        }
        vnode_put(vp);
        if (error || !strcmp(*action, "kept"))
            return error;
    } else if (error == ENOENT) {
        *action = "created";
    } else {
        return error;
    }
    return write_new(path, f);
}

/*
 * Apple's VirtualAudio.plugin is parked in HAL.disabled/ by
 * build/prepare-ios-root.py. Boot-arg audio-va=1 moves it back into HAL/;
 * without it, a restored plug-in is moved back out again, so any later
 * kernel can undo the change. A plain directory rename on one volume:
 * nothing is copied or deleted.
 */
static int move_virtual_audio(const char *from_dir, const char *to_dir)
{
    vfs_context_t ctx = vfs_context_current();
    char from_path[128], to_path[128];
    char from_name[] = PEARL_AUDIO_VA_BUNDLE, to_name[] = PEARL_AUDIO_VA_BUNDLE;
    vnode_t fdvp = NULL, fvp = NULL, tdvp = NULL, tvp = NULL;
    struct componentname fcn, tcn;
    snprintf(from_path, sizeof(from_path), "%s/%s", from_dir, PEARL_AUDIO_VA_BUNDLE);
    snprintf(to_path, sizeof(to_path), "%s/%s", to_dir, PEARL_AUDIO_VA_BUNDLE);

    int error = vnode_lookup(from_path, VNODE_LOOKUP_NOFOLLOW, &fvp, ctx);
    if (error == ENOENT) {
        /* Nothing to move: fine only if it is already at the destination. */
        error = vnode_lookup(to_path, VNODE_LOOKUP_NOFOLLOW, &tvp, ctx);
        if (!error) {
            vnode_put(tvp);
            return EALREADY;
        }
        return ENOENT;
    }
    if (!error)
        error = check_dir(fvp);
    if (!error) {
        error = vnode_lookup(to_path, VNODE_LOOKUP_NOFOLLOW, &tvp, ctx);
        if (!error) {
            error = EEXIST; /* both exist: leave it alone */
        } else if (error == ENOENT) {
            error = 0;
        }
    }
    if (!error)
        error = vnode_lookup(from_dir, 0, &fdvp, ctx);
    if (!error)
        error = check_dir(fdvp);
    if (!error)
        error = vnode_lookup(to_dir, 0, &tdvp, ctx);
    if (!error)
        error = check_dir(tdvp);
    if (!error && vnode_mount(fdvp) != vnode_mount(tdvp))
        error = EXDEV;
    if (!error) {
        name_component(&fcn, from_name, DELETE);
        name_component(&tcn, to_name, RENAME);
        error = VNOP_RENAME(fdvp, fvp, &fcn, tdvp, NULL, &tcn, ctx);
    }
    if (!error) {
        vnode_update_identity(fvp, tdvp, to_name, (int)strlen(to_name), 0,
                              VNODE_UPDATE_NAME | VNODE_UPDATE_PARENT);
        cache_purge_negatives(tdvp);
        VNOP_FSYNC(fdvp, MNT_WAIT, ctx);
        error = VNOP_FSYNC(tdvp, MNT_WAIT, ctx);
    }
    if (tvp)
        vnode_put(tvp);
    if (tdvp)
        vnode_put(tdvp);
    if (fdvp)
        vnode_put(fdvp);
    if (fvp)
        vnode_put(fvp);
    return error;
}

static void virtual_audio_select(void)
{
    int enable = 0;
    PE_parse_boot_argn("audio-va", &enable, sizeof(enable));
    const char *from = enable == 1 ? PEARL_AUDIO_VA_OFF_DIR : PEARL_AUDIO_VA_ON_DIR;
    const char *to = enable == 1 ? PEARL_AUDIO_VA_ON_DIR : PEARL_AUDIO_VA_OFF_DIR;
    int error = move_virtual_audio(from, to);
    if (enable != 1 && error != 0 && error != EALREADY) {
        /* Read-only APFS rootfs cannot rename VirtualAudio.plugin; shadow
         * /Library/Audio/Plug-Ins/HAL with an empty ramfs so mediaserverd
         * selects PearlAudio.driver instead of silent VirtualAudio. */
        int merr = mount_ramfs_over(PEARL_AUDIO_VA_ON_DIR);
        if (!merr) {
            g_va_ramfs_used = 1;
            error = 0;
        }
    }
    g_va_rc = (error == EALREADY) ? 0 : error;
    printf("YukinoXNU: AUD VA %s %s error=%d\n", PEARL_AUDIO_VA_BUNDLE,
           error == EALREADY ? (enable == 1 ? "already enabled" : "already disabled")
           : error ? "move failed" : (enable == 1 ? "enabled" : "disabled"),
           g_va_rc);
}

void pearl_audio_hal_install(void)
{
    int writable = 0;
    const struct pearl_audio_hal_file *files = NULL;
    unsigned count = pearl_audio_hal_bundle(&files);

    if (!count) {
        g_hal_install_rc = ENOENT;
        printf("YukinoXNU: AUD HAL bundle not built in; skipped\n");
        return;
    }
    PE_parse_boot_argn("yukino-root-rw", &writable, sizeof(writable));
    if (writable != 1) {
        g_hal_install_rc = EROFS;
        printf("YukinoXNU: AUD HAL root not writable (yukino-root-rw=%d); skipped\n",
               writable);
        return;
    }
    virtual_audio_select();
    int bad = pearl_audio_hal_validate(files, count);
    if (bad) {
        g_hal_install_rc = EINVAL;
        printf("YukinoXNU: AUD HAL bundle rejected (%d)\n", bad);
        return;
    }
    vnode_t dir = NULL;
    int error = ensure_bundle_dir(&dir);
    if (error) {
        g_hal_install_rc = error;
        printf("YukinoXNU: AUD HAL bundle directory error=%d\n", error);
        return;
    }
    for (unsigned i = 0; i < count && !error; i++) {
        const char *action = "failed";
        error = install_one(dir, &files[i], &action);
        printf("YukinoXNU: AUD HAL %s %s bytes=%u error=%d\n", files[i].name,
               action, files[i].bytes, error);
    }
    vnode_put(dir);
    g_hal_install_rc = error;
    printf("YukinoXNU: AUD HAL PearlAudio.driver %s\n",
           error ? "NOT installed" : "installed; mediaserverd may load it");
}
