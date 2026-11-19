/* SPDX-License-Identifier: MIT */
#pragma once
#include <CommonCrypto/CommonDigest.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* The original packages in Pearl's writable Data tree are owned by mobile,
 * unlike the root-owned system directories above them. This policy is only
 * selected for the pinned staged-system-app subtree; ordinary callers keep
 * their exact owner requirement. Package hashes are still mandatory. */
#define PEARL_SA_ORIGINAL_STAGE_OWNER ((uid_t)-1)

static int pearl_sa_owner_matches(uid_t actual, uid_t required)
{
    return required == PEARL_SA_ORIGINAL_STAGE_OWNER
        ? (actual == 0 || actual == 501) : actual == required;
}

static int pearl_sa_original_stage_path(const char *path)
{
    static const char root[] = "/private/var/staged_system_apps";
    size_t bytes = sizeof root - 1;
    return path && !strncmp(path, root, bytes) &&
           (!path[bytes] || path[bytes] == '/');
}

static int pearl_sa_name(const char *name)
{
    return name && *name && strlen(name) <= 255 && !strchr(name, '/') &&
           strcmp(name, ".") && strcmp(name, "..");
}

/* Ignore access time: reading the original package must not weaken checks for
 * changes to its bytes, permissions or directory entries. */
static int pearl_sa_stat_same(const struct stat *before, const struct stat *after)
{
    return before->st_dev == after->st_dev && before->st_ino == after->st_ino &&
        before->st_mode == after->st_mode && before->st_uid == after->st_uid &&
        before->st_gid == after->st_gid && before->st_nlink == after->st_nlink &&
        before->st_size == after->st_size && before->st_mtime == after->st_mtime &&
        before->st_ctime == after->st_ctime &&
#ifdef __APPLE__
        before->st_mtimespec.tv_nsec == after->st_mtimespec.tv_nsec &&
        before->st_ctimespec.tv_nsec == after->st_ctimespec.tv_nsec;
#else
        before->st_mtim.tv_nsec == after->st_mtim.tv_nsec &&
        before->st_ctim.tv_nsec == after->st_ctim.tv_nsec;
#endif
}

static int pearl_sa_directory(int parent, const char *name, uid_t owner,
                              char *why, size_t size)
{
    if (!pearl_sa_name(name)) {
        snprintf(why, size, "invalid directory component");
        return -1;
    }
    int fd = openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    struct stat st, named;
    if (fd < 0) {
        snprintf(why, size, "cannot open directory %s errno=%d", name, errno);
        return -1;
    }
    if (fstat(fd, &st)) {
        snprintf(why, size, "cannot stat directory %s errno=%d", name, errno);
        close(fd); return -1;
    }
    if (!S_ISDIR(st.st_mode) || !pearl_sa_owner_matches(st.st_uid, owner) ||
        (st.st_mode & 0022) ||
        fstatat(parent, name, &named, AT_SYMLINK_NOFOLLOW) ||
        !pearl_sa_stat_same(&st, &named)) {
        snprintf(why, size, "directory %s uid=%u mode=%#o rejected (%s owner policy)",
            name, (unsigned)st.st_uid, (unsigned)st.st_mode,
            owner == PEARL_SA_ORIGINAL_STAGE_OWNER ? "original stage 0/501" : "exact");
        close(fd);
        return -1;
    }
    return fd;
}

/* Returns the verified descriptor at offset zero. The caller closes it. */
static int pearl_sa_file(int directory, const char *name, uid_t owner,
                        size_t bytes, const unsigned char hash[32], int executable,
                        char *why, size_t size)
{
    if (!pearl_sa_name(name) || !bytes || bytes > (256U << 20)) {
        snprintf(why, size, "invalid file specification");
        return -1;
    }
    int fd = openat(directory, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    struct stat before, after, named;
    if (fd < 0 || fstat(fd, &before) || !S_ISREG(before.st_mode) ||
        !pearl_sa_owner_matches(before.st_uid, owner) || (before.st_mode & 0022) ||
        before.st_size < 0 || (uint64_t)before.st_size != bytes ||
        (executable && !(before.st_mode & 0111))) {
        snprintf(why, size, "file %s is absent, unsafe, wrong-size or not executable", name);
        if (fd >= 0) close(fd);
        return -1;
    }
    CC_SHA256_CTX context;
    CC_SHA256_Init(&context);
    unsigned char block[16384], actual[32];
    size_t read_bytes = 0;
    for (;;) {
        ssize_t got = read(fd, block, sizeof block);
        if (got < 0 && errno == EINTR) continue;
        if (got < 0) {
            snprintf(why, size, "cannot read %s", name);
            close(fd); return -1;
        }
        if (!got) break;
        read_bytes += (size_t)got;
        if (read_bytes > bytes) {
            snprintf(why, size, "file %s changed while reading", name);
            close(fd); return -1;
        }
        CC_SHA256_Update(&context, block, (CC_LONG)got);
    }
    CC_SHA256_Final(actual, &context);
    if (read_bytes != bytes || memcmp(actual, hash, 32) || fstat(fd, &after) ||
        !pearl_sa_stat_same(&before, &after) ||
        fstatat(directory, name, &named, AT_SYMLINK_NOFOLLOW) ||
        !pearl_sa_stat_same(&after, &named) ||
        lseek(fd, 0, SEEK_SET) != 0) {
        snprintf(why, size, "original %s hash or identity differs", name);
        close(fd); return -1;
    }
    return fd;
}
