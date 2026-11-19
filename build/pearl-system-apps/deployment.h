/* SPDX-License-Identifier: MIT */
#pragma once
#include "validation.h"
#include <dirent.h>
#include <stdarg.h>
#include <stdlib.h>
#include <sys/statvfs.h>
#ifdef __APPLE__
#include <sys/stdio.h>
#else
#include <sys/syscall.h>
#endif

#define PEARL_SA_MAX_DEPTH 32U
#define PEARL_SA_MAX_ENTRIES 20000U
#define PEARL_SA_MAX_FILE_BYTES (256ULL << 20)
#define PEARL_SA_MAX_TREE_BYTES (1ULL << 30)
#define PEARL_SA_SPACE_RESERVE (64ULL << 20)
#define PEARL_SA_LINK_BYTES 4096U

struct pearl_sa_tree {
    uint64_t bytes;
    unsigned files, directories, links, entries;
};

struct pearl_sa_deployment {
    int applications, stage, bundle, published;
    char stage_name[96], bundle_name[256];
    struct stat stage_identity, bundle_identity;
};

static int pearl_sa_error(char *why, size_t size, const char *format, ...)
    __attribute__((format(printf, 3, 4)));
static int pearl_sa_error(char *why, size_t size, const char *format, ...)
{
    va_list args; va_start(args, format); vsnprintf(why, size, format, args); va_end(args);
    return -1;
}

static int pearl_sa_node_safe(const struct stat *st, uid_t owner, int destination)
{
    if (!pearl_sa_owner_matches(st->st_uid, owner) || (destination && st->st_gid != 0)) return 0;
    if (S_ISLNK(st->st_mode)) return 1; /* symlink permissions are not access permissions */
    return (S_ISREG(st->st_mode) || S_ISDIR(st->st_mode)) &&
        !(st->st_mode & (0022 | S_ISUID | S_ISGID | S_ISVTX));
}

static int pearl_sa_named_same(int parent, const char *name, int fd, const struct stat *before)
{
    struct stat after, named;
    return !fstat(fd, &after) && pearl_sa_stat_same(before, &after) &&
        !fstatat(parent, name, &named, AT_SYMLINK_NOFOLLOW) && pearl_sa_stat_same(&after, &named);
}

static int pearl_sa_same_inode(const struct stat *a, const struct stat *b)
{
    return a->st_dev == b->st_dev && a->st_ino == b->st_ino &&
        (a->st_mode & S_IFMT) == (b->st_mode & S_IFMT);
}

/* Opening "." relative to a held descriptor creates an independent directory
 * cursor, without following any source or destination pathname symlink. */
static DIR *pearl_sa_directory_stream(int directory)
{
    int fd = openat(directory, ".", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return NULL;
    DIR *stream = fdopendir(fd);
    if (!stream) close(fd);
    return stream;
}

enum pearl_sa_walk_mode { PEARL_SA_SCAN, PEARL_SA_COPY, PEARL_SA_COMPARE };

static int pearl_sa_regular(int source, int destination, const char *name,
    const struct stat *named, uid_t owner, enum pearl_sa_walk_mode mode, char *why, size_t size)
{
    int from = -1, to = -1, result = -1;
    struct stat before, after, copied, destination_before;
    from = openat(source, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (from < 0 || fstat(from, &before) || !pearl_sa_stat_same(named, &before)) {
        pearl_sa_error(why, size, "source file changed/open failed %s errno=%d", name, errno); goto done;
    }
    if (!pearl_sa_node_safe(&before, owner, 0) || !S_ISREG(before.st_mode)) {
        pearl_sa_error(why, size, "unsafe source file %s uid=%u mode=%#o", name,
            (unsigned)before.st_uid, (unsigned)before.st_mode); goto done;
    }
    if (mode == PEARL_SA_SCAN) {
        result = pearl_sa_named_same(source, name, from, &before) ? 0 :
            pearl_sa_error(why, size, "source file identity changed %s", name);
        goto done;
    }
    if (mode == PEARL_SA_COPY) {
        to = openat(destination, name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (to < 0 || fchown(to, 0, 0)) {
            pearl_sa_error(why, size, "create/root-own copied file %s errno=%d", name, errno); goto done;
        }
    } else {
        to = openat(destination, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
        if (to < 0 || fstat(to, &destination_before) || !S_ISREG(destination_before.st_mode) ||
            !pearl_sa_node_safe(&destination_before, 0, 1) ||
            destination_before.st_size != before.st_size ||
            (destination_before.st_mode & 0777) != (before.st_mode & 0777)) {
            pearl_sa_error(why, size, "copied file type/owner/mode/size differs %s errno=%d", name, errno); goto done;
        }
    }
    unsigned char block[16384], other[16384];
    uint64_t remaining = (uint64_t)before.st_size;
    while (remaining) {
        size_t want = remaining < sizeof block ? (size_t)remaining : sizeof block;
        ssize_t got = read(from, block, want);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) {
            pearl_sa_error(why, size, "source read failed/short %s errno=%d", name, errno); goto done;
        }
        size_t position = 0;
        while (position < (size_t)got) {
            ssize_t n = mode == PEARL_SA_COPY
                ? write(to, block + position, (size_t)got - position)
                : read(to, other + position, (size_t)got - position);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) {
                pearl_sa_error(why, size, "destination %s failed/short %s errno=%d",
                    mode == PEARL_SA_COPY ? "write" : "read", name, errno); goto done;
            }
            position += (size_t)n;
        }
        if (mode == PEARL_SA_COMPARE && memcmp(block, other, (size_t)got)) {
            pearl_sa_error(why, size, "copied bytes differ %s", name); goto done;
        }
        remaining -= (uint64_t)got;
    }
    ssize_t tail;
    do { tail = read(from, block, 1); } while (tail < 0 && errno == EINTR);
    if (tail != 0 || !pearl_sa_named_same(source, name, from, &before)) {
        pearl_sa_error(why, size, "source file changed while copying/comparing %s", name); goto done;
    }
    if (mode == PEARL_SA_COPY) {
        if (fchmod(to, before.st_mode & 0777) || fsync(to)) {
            pearl_sa_error(why, size, "chmod/sync copied file %s errno=%d", name, errno); goto done;
        }
        if (fstat(to, &after) || !S_ISREG(after.st_mode) || !pearl_sa_node_safe(&after, 0, 1) ||
            after.st_size != before.st_size || (after.st_mode & 0777) != (before.st_mode & 0777) ||
            fstatat(destination, name, &copied, AT_SYMLINK_NOFOLLOW) || !pearl_sa_stat_same(&after, &copied)) {
            pearl_sa_error(why, size, "copied file identity differs %s", name); goto done;
        }
    } else {
        do { tail = read(to, other, 1); } while (tail < 0 && errno == EINTR);
        if (tail != 0 || !pearl_sa_named_same(destination, name, to, &destination_before)) {
            pearl_sa_error(why, size, "destination file changed while comparing %s", name); goto done;
        }
    }
    result = 0;
done:
    if (to >= 0 && close(to) && !result) result = pearl_sa_error(why, size, "close copied file %s errno=%d", name, errno);
    if (from >= 0) close(from);
    return result;
}

static int pearl_sa_link(int source, int destination, const char *name, const struct stat *before,
    enum pearl_sa_walk_mode mode, char *why, size_t size)
{
    char target[PEARL_SA_LINK_BYTES], other[PEARL_SA_LINK_BYTES];
    struct stat after, copied;
    ssize_t bytes = readlinkat(source, name, target, sizeof target);
    if (bytes <= 0 || (size_t)bytes >= sizeof target ||
        fstatat(source, name, &after, AT_SYMLINK_NOFOLLOW) || !pearl_sa_stat_same(before, &after))
        return pearl_sa_error(why, size, "source symlink changed/too long %s errno=%d", name, errno);
    target[bytes] = 0;
    if (mode == PEARL_SA_COPY) {
        if (symlinkat(target, destination, name) || fchownat(destination, name, 0, 0, AT_SYMLINK_NOFOLLOW))
            return pearl_sa_error(why, size, "create/root-own copied symlink %s errno=%d", name, errno);
    } else if (mode == PEARL_SA_COMPARE) {
        if (fstatat(destination, name, &copied, AT_SYMLINK_NOFOLLOW) ||
            !S_ISLNK(copied.st_mode) || !pearl_sa_node_safe(&copied, 0, 1))
            return pearl_sa_error(why, size, "copied symlink type/owner differs %s", name);
        ssize_t count = readlinkat(destination, name, other, sizeof other);
        if (count != bytes || memcmp(target, other, (size_t)bytes) ||
            fstatat(destination, name, &after, AT_SYMLINK_NOFOLLOW) || !pearl_sa_stat_same(&copied, &after))
            return pearl_sa_error(why, size, "copied symlink target/identity differs %s", name);
    }
    return 0;
}

static int pearl_sa_walk(int source, int destination, uid_t owner, enum pearl_sa_walk_mode mode,
    unsigned depth, struct pearl_sa_tree *tree, char *why, size_t size)
{
    struct stat before, after, destination_before;
    if (depth > PEARL_SA_MAX_DEPTH || ++tree->entries > PEARL_SA_MAX_ENTRIES ||
        fstat(source, &before) || !S_ISDIR(before.st_mode) || !pearl_sa_node_safe(&before, owner, 0))
        return pearl_sa_error(why, size, "source directory unsafe or tree limits exceeded depth=%u", depth);
    ++tree->directories;
    if (mode != PEARL_SA_SCAN && (fstat(destination, &destination_before) ||
        !S_ISDIR(destination_before.st_mode) || !pearl_sa_node_safe(&destination_before, 0, 1) ||
        (mode == PEARL_SA_COMPARE && (destination_before.st_mode & 0777) != (before.st_mode & 0777))))
        return pearl_sa_error(why, size, "destination directory type/owner/mode differs depth=%u", depth);
    DIR *stream = pearl_sa_directory_stream(source);
    if (!stream) return pearl_sa_error(why, size, "cannot enumerate source directory depth=%u errno=%d", depth, errno);
    int result = 0; unsigned children = 0;
    for (;;) {
        errno = 0; struct dirent *entry = readdir(stream);
        if (!entry) { if (errno) result = pearl_sa_error(why, size, "source readdir failed errno=%d", errno); break; }
        const char *name = entry->d_name;
        if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
        struct stat st;
        if (!pearl_sa_name(name) || fstatat(source, name, &st, AT_SYMLINK_NOFOLLOW) ||
            !pearl_sa_node_safe(&st, owner, 0) || ++children > PEARL_SA_MAX_ENTRIES) {
            result = pearl_sa_error(why, size, "unsafe source entry depth=%u name=%s errno=%d", depth, name, errno); break;
        }
        if (S_ISDIR(st.st_mode)) {
            int from = pearl_sa_directory(source, name, owner, why, size), to = -1;
            if (from < 0) { result = -1; break; }
            if (mode == PEARL_SA_COPY && mkdirat(destination, name, 0700))
                result = pearl_sa_error(why, size, "create copied directory %s errno=%d", name, errno);
            if (!result && mode != PEARL_SA_SCAN) {
                to = pearl_sa_directory(destination, name, 0, why, size);
                if (to < 0 || (mode == PEARL_SA_COPY && fchown(to, 0, 0)))
                    result = pearl_sa_error(why, size, "open/root-own copied directory %s errno=%d", name, errno);
            }
            if (!result) result = pearl_sa_walk(from, to, owner, mode, depth + 1, tree, why, size);
            if (!result && !pearl_sa_named_same(source, name, from, &st))
                result = pearl_sa_error(why, size, "source directory changed %s", name);
            if (!result && mode != PEARL_SA_SCAN && (fstat(to, &after) ||
                !pearl_sa_named_same(destination, name, to, &after)))
                result = pearl_sa_error(why, size, "copied directory identity changed %s", name);
            if (to >= 0) close(to);
            close(from);
        } else {
            if (++tree->entries > PEARL_SA_MAX_ENTRIES) result = pearl_sa_error(why, size, "tree entry limit exceeded");
            else if (S_ISREG(st.st_mode)) {
                if (st.st_size < 0 || (uint64_t)st.st_size > PEARL_SA_MAX_FILE_BYTES ||
                    (uint64_t)st.st_size > PEARL_SA_MAX_TREE_BYTES - tree->bytes)
                    result = pearl_sa_error(why, size, "tree/file byte limit exceeded %s", name);
                else {
                    ++tree->files; tree->bytes += (uint64_t)st.st_size;
                    result = pearl_sa_regular(source, destination, name, &st, owner, mode, why, size);
                }
            } else if (S_ISLNK(st.st_mode)) {
                ++tree->links; result = pearl_sa_link(source, destination, name, &st, mode, why, size);
            } else result = pearl_sa_error(why, size, "special file rejected %s mode=%#o", name, (unsigned)st.st_mode);
        }
        if (result) break;
    }
    closedir(stream);
    if (!result && (fstat(source, &after) || !pearl_sa_stat_same(&before, &after)))
        result = pearl_sa_error(why, size, "source tree changed during traversal depth=%u", depth);
    if (!result && mode == PEARL_SA_COMPARE) {
        stream = pearl_sa_directory_stream(destination);
        if (!stream) result = pearl_sa_error(why, size, "cannot enumerate destination depth=%u errno=%d", depth, errno);
        else {
            unsigned actual = 0;
            for (;;) {
                errno = 0; struct dirent *entry = readdir(stream);
                if (!entry) { if (errno) result = pearl_sa_error(why, size, "destination readdir failed errno=%d", errno); break; }
                if (strcmp(entry->d_name, ".") && strcmp(entry->d_name, "..") && ++actual > PEARL_SA_MAX_ENTRIES) {
                    result = pearl_sa_error(why, size, "destination entry limit exceeded"); break;
                }
            }
            closedir(stream);
            if (!result && (actual != children || fstat(destination, &after) ||
                !pearl_sa_stat_same(&destination_before, &after)))
                result = pearl_sa_error(why, size, "destination tree has extra entries or changed depth=%u", depth);
        }
    } else if (!result && mode == PEARL_SA_COPY && (fchmod(destination, before.st_mode & 0777) || fsync(destination)))
        result = pearl_sa_error(why, size, "chmod/sync copied directory depth=%u errno=%d", depth, errno);
    return result;
}

static int pearl_sa_tree_check(int source, int destination, uid_t owner, unsigned files,
    uint64_t bytes, struct pearl_sa_tree *tree, char *why, size_t size)
{
    memset(tree, 0, sizeof *tree);
    if (!files || files > PEARL_SA_MAX_ENTRIES || !bytes || bytes > PEARL_SA_MAX_TREE_BYTES)
        return pearl_sa_error(why, size, "invalid pinned full-package totals");
    int result = pearl_sa_walk(source, destination, owner,
        destination < 0 ? PEARL_SA_SCAN : PEARL_SA_COMPARE, 0, tree, why, size);
    if (!result && (tree->files != files || tree->bytes != bytes))
        result = pearl_sa_error(why, size, "original full-package totals differ files=%u/%u bytes=%llu/%llu",
            tree->files, files, (unsigned long long)tree->bytes, (unsigned long long)bytes);
    return result;
}

static int pearl_sa_space(int applications, const struct pearl_sa_tree *tree, char *why, size_t size)
{
    struct statvfs volume;
    if (fstatvfs(applications, &volume)) return pearl_sa_error(why, size, "cannot inspect Applications space errno=%d", errno);
    uint64_t block = volume.f_frsize ? volume.f_frsize : volume.f_bsize;
    uint64_t available_blocks = volume.f_bavail;
    if (!block || block > (1ULL << 20) || available_blocks > UINT64_MAX / block ||
        tree->entries > (UINT64_MAX - tree->bytes - PEARL_SA_SPACE_RESERVE) / block)
        return pearl_sa_error(why, size, "invalid/overflowing Applications space accounting");
    uint64_t available = available_blocks * block;
    uint64_t needed = tree->bytes + (uint64_t)tree->entries * block + PEARL_SA_SPACE_RESERVE;
    if (available < needed) return pearl_sa_error(why, size, "insufficient Applications space available=%llu required=%llu reserve=%llu",
        (unsigned long long)available, (unsigned long long)needed, (unsigned long long)PEARL_SA_SPACE_RESERVE);
    return 0;
}

static void pearl_sa_deployment_init(struct pearl_sa_deployment *deployment)
{
    memset(deployment, 0, sizeof *deployment);
    deployment->applications = deployment->stage = deployment->bundle = -1;
}

/* Only used below a fresh root-owned 0700 stage created by this transaction.
 * Refuse unexpected types/owners, and unlink symlinks rather than their target. */
static int pearl_sa_remove_created(int directory, unsigned depth, unsigned *entries)
{
    if (depth > PEARL_SA_MAX_DEPTH) return -1;
    DIR *stream = pearl_sa_directory_stream(directory);
    if (!stream) return -1;
    int result = 0;
    for (;;) {
        errno = 0; struct dirent *entry = readdir(stream);
        if (!entry) { if (errno) result = -1; break; }
        const char *name = entry->d_name;
        if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
        struct stat before, after;
        if (++*entries > PEARL_SA_MAX_ENTRIES + 1 || !pearl_sa_name(name) ||
            fstatat(directory, name, &before, AT_SYMLINK_NOFOLLOW) || !pearl_sa_node_safe(&before, 0, 1)) { result = -1; break; }
        if (S_ISDIR(before.st_mode)) {
            int fd = pearl_sa_directory(directory, name, 0, NULL, 0);
            if (fd < 0) { result = -1; break; }
            result = pearl_sa_remove_created(fd, depth + 1, entries);
            close(fd);
        }
        if (result || fstatat(directory, name, &after, AT_SYMLINK_NOFOLLOW) ||
            !pearl_sa_same_inode(&before, &after) ||
            unlinkat(directory, name, S_ISDIR(before.st_mode) ? AT_REMOVEDIR : 0)) { result = -1; break; }
    }
    closedir(stream); return result;
}

static int pearl_sa_deployment_dispose(struct pearl_sa_deployment *deployment, char *why, size_t size)
{
    int result = 0;
    if (deployment->bundle >= 0) close(deployment->bundle);
    if (deployment->stage >= 0) {
        struct stat held, named; unsigned entries = 0;
        if (fstat(deployment->stage, &held) ||
            !pearl_sa_same_inode(&deployment->stage_identity, &held) || !pearl_sa_node_safe(&held, 0, 1) ||
            fstatat(deployment->applications, deployment->stage_name, &named, AT_SYMLINK_NOFOLLOW) ||
            !pearl_sa_same_inode(&held, &named) || pearl_sa_remove_created(deployment->stage, 0, &entries) ||
            fstatat(deployment->applications, deployment->stage_name, &named, AT_SYMLINK_NOFOLLOW) ||
            !pearl_sa_same_inode(&held, &named) || unlinkat(deployment->applications, deployment->stage_name, AT_REMOVEDIR))
            result = pearl_sa_error(why, size, "created stage cleanup refused/failed name=%s errno=%d", deployment->stage_name, errno);
        close(deployment->stage);
    }
    if (deployment->applications >= 0) close(deployment->applications);
    pearl_sa_deployment_init(deployment);
    return result;
}

/* Caller verifies the pinned Info/executables in bundle and compares the full
 * tree before publish. On any pre-publish failure, dispose removes only this
 * invocation's stage. A published bundle is retained even if native LS fails. */
static int pearl_sa_deployment_prepare(int source, int applications, const char *name, uid_t owner,
    unsigned files, uint64_t bytes, struct pearl_sa_deployment *deployment,
    struct pearl_sa_tree *tree, char *why, size_t size)
{
    pearl_sa_deployment_init(deployment);
    struct stat parent, existing;
    if (!pearl_sa_name(name) || strlen(name) < 5 || strcmp(name + strlen(name) - 4, ".app") ||
        fstat(applications, &parent) || !S_ISDIR(parent.st_mode) || !pearl_sa_node_safe(&parent, 0, 0))
        return pearl_sa_error(why, size, "invalid Applications parent or original app name");
    if (!fstatat(applications, name, &existing, AT_SYMLINK_NOFOLLOW))
        return pearl_sa_error(why, size, "Applications target already exists %s", name);
    if (errno != ENOENT) return pearl_sa_error(why, size, "cannot inspect Applications target %s errno=%d", name, errno);
    if (pearl_sa_tree_check(source, -1, owner, files, bytes, tree, why, size) || pearl_sa_space(applications, tree, why, size)) return -1;
    deployment->applications = dup(applications);
    if (deployment->applications < 0) return pearl_sa_error(why, size, "cannot hold Applications descriptor errno=%d", errno);
    memcpy(deployment->bundle_name, name, strlen(name) + 1);
    int created = 0;
    for (unsigned attempt = 0; attempt < 8; ++attempt) {
        snprintf(deployment->stage_name, sizeof deployment->stage_name, ".pearl-system-apps-%u-%08x-%08x",
            (unsigned)getpid(), arc4random(), arc4random());
        if (!mkdirat(applications, deployment->stage_name, 0700)) { created = 1; break; }
        if (errno != EEXIST) break;
    }
    if (!created) return pearl_sa_error(why, size, "cannot create independent Applications stage errno=%d", errno);
    deployment->stage = pearl_sa_directory(applications, deployment->stage_name, 0, why, size);
    if (deployment->stage < 0 || fchown(deployment->stage, 0, 0) || fchmod(deployment->stage, 0700) ||
        fstat(deployment->stage, &deployment->stage_identity))
        return pearl_sa_error(why, size, "cannot hold/root-own created stage %s errno=%d", deployment->stage_name, errno);
    if (mkdirat(deployment->stage, name, 0700)) return pearl_sa_error(why, size, "cannot create staged bundle %s errno=%d", name, errno);
    deployment->bundle = pearl_sa_directory(deployment->stage, name, 0, why, size);
    if (deployment->bundle < 0 || fchown(deployment->bundle, 0, 0) ||
        fstat(deployment->bundle, &deployment->bundle_identity))
        return pearl_sa_error(why, size, "cannot hold/root-own staged bundle %s errno=%d", name, errno);
    memset(tree, 0, sizeof *tree);
    if (pearl_sa_walk(source, deployment->bundle, owner, PEARL_SA_COPY, 0, tree, why, size)) return -1;
    if (tree->files != files || tree->bytes != bytes)
        return pearl_sa_error(why, size, "copied full-package totals differ files=%u/%u bytes=%llu/%llu",
            tree->files, files, (unsigned long long)tree->bytes, (unsigned long long)bytes);
    return 0;
}

static int pearl_sa_rename_exclusive(int from, const char *source, int to, const char *destination)
{
#ifdef __APPLE__
    return renameatx_np(from, source, to, destination, RENAME_EXCL);
#else
    /* Linux host fixtures exercise the same atomic no-replace guarantee. */
    return (int)syscall(SYS_renameat2, from, source, to, destination, 1U);
#endif
}

static int pearl_sa_deployment_publish(struct pearl_sa_deployment *deployment, char *why, size_t size)
{
    struct stat held, named;
    if (deployment->stage < 0 || deployment->bundle < 0 || deployment->published ||
        fstat(deployment->stage, &held) || !pearl_sa_same_inode(&deployment->stage_identity, &held) ||
        !pearl_sa_node_safe(&held, 0, 1) ||
        fstatat(deployment->applications, deployment->stage_name, &named, AT_SYMLINK_NOFOLLOW) || !pearl_sa_same_inode(&held, &named) ||
        fstat(deployment->bundle, &held) || !pearl_sa_same_inode(&deployment->bundle_identity, &held) ||
        !pearl_sa_node_safe(&held, 0, 1) ||
        fstatat(deployment->stage, deployment->bundle_name, &named, AT_SYMLINK_NOFOLLOW) || !pearl_sa_same_inode(&held, &named))
        return pearl_sa_error(why, size, "created stage/bundle identity changed before publish");
    if (fsync(deployment->bundle) || fsync(deployment->stage))
        return pearl_sa_error(why, size, "sync complete stage before publish errno=%d", errno);
    if (pearl_sa_rename_exclusive(deployment->stage, deployment->bundle_name,
        deployment->applications, deployment->bundle_name))
        return pearl_sa_error(why, size, "atomic publish refused %s errno=%d (target preserved)", deployment->bundle_name, errno);
    deployment->published = 1;
    if (fsync(deployment->applications))
        return pearl_sa_error(why, size, "published complete bundle but Applications sync failed %s errno=%d (bundle retained)", deployment->bundle_name, errno);
    return 0;
}
