/* Bounded /var snapshot. Volatile-directory exclusions and the kept file flags
 * follow HakiOS var_store.c at 63fc2b4633bac3af8e57dadab9f5a8d4cb940438;
 * no raw-device offsets, old headers or old handshake are used. */
#include "var.h"
#include "sha.h"
#include "archive_compat.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/xattr.h>
#include <unistd.h>

struct hardlink { dev_t device; ino_t inode; char *path; };
struct packer {
    struct pv_io *io;
    struct archive *archive;
    struct pv_stats stats;
    pv_sha_context sha;
    int root;
    dev_t device;
    struct hardlink *links;
    unsigned link_count;
    uint64_t metadata;
    unsigned char buffer[PV_CHUNK];
    unsigned char xvalue[PV_MAX_XATTR];
};

static void le32(unsigned char *p, uint32_t n)
{ for (unsigned i = 0; i < 4; ++i) p[i] = (unsigned char)(n >> (8 * i)); }
static void le64(unsigned char *p, uint64_t n)
{ for (unsigned i = 0; i < 8; ++i) p[i] = (unsigned char)(n >> (8 * i)); }

static int emit(struct packer *p, const void *data, size_t size)
{
    if (pv_deadline(p->io)) return -1;
    if (p->io->bytes > p->io->limit || size > p->io->limit - p->io->bytes) { errno = EFBIG; return -1; }
    if (p->io->append(p->io->context, data, size)) return -1;
    pv_sha_update(&p->sha, data, size);
    p->io->bytes += size;
    return 0;
}

static la_ssize_t write_archive(struct archive *a, void *context, const void *data, size_t size)
{
    struct packer *p = context;
    if (emit(p, data, size)) {
        archive_set_error(a, errno, "bounded archive output failed");
        return -1;
    }
    return (la_ssize_t)size;
}

static bool volatile_directory(const char *path)
{
    static const char *const skip[] = {"tmp", "run", "vm", "log", "logs", "db/diagnostics",
        "db/uuidtext", "jb", "staged_system_apps", NULL};
    for (unsigned i = 0; skip[i]; ++i)
        if (!strcmp(path, skip[i])) return true;
    return false;
}

static ssize_t xlist(int fd, const char *name, void *buffer, size_t size)
{
#ifdef __APPLE__
    return fd >= 0 ? flistxattr(fd, buffer, size, 0) : listxattr(name, buffer, size, XATTR_NOFOLLOW);
#else
    return fd >= 0 ? flistxattr(fd, buffer, size) : llistxattr(name, buffer, size);
#endif
}
static ssize_t xget(int fd, const char *name, const char *attribute, void *buffer, size_t size)
{
#ifdef __APPLE__
    return fd >= 0 ? fgetxattr(fd, attribute, buffer, size, 0, 0) : getxattr(name, attribute, buffer, size, 0, XATTR_NOFOLLOW);
#else
    return fd >= 0 ? fgetxattr(fd, attribute, buffer, size) : lgetxattr(name, attribute, buffer, size);
#endif
}

static int add_xattrs(struct packer *p, struct archive_entry *entry, int fd, int parent, const char *name)
{
    char names[16384];
    bool changed_cwd = fd < 0;
    if (changed_cwd && fchdir(parent)) return -1;
    ssize_t count = xlist(fd, name, names, sizeof(names));
    int result = 0, error = errno;
    uint64_t packed = 0;
    unsigned attributes = 0;
    if (count < 0 && error != ENOTSUP && error != EOPNOTSUPP) result = -1;
    for (size_t at = 0; result == 0 && count > 0 && at < (size_t)count;) {
        size_t length = strnlen(names + at, (size_t)count - at);
        if (!length || length == (size_t)count - at || length > 255 || ++attributes > 128) {
            result = -1; error = EFBIG; break;
        }
        ssize_t bytes = xget(fd, name, names + at, p->xvalue, sizeof(p->xvalue));
        if (bytes < 0) { result = -1; error = errno; break; }
        packed += length + (uint64_t)bytes;
        p->metadata += length + (uint64_t)bytes;
        if (packed > PV_MAX_XPACK || p->metadata > PV_MAX_METADATA) {
            result = -1; error = EFBIG; break;
        }
        archive_entry_xattr_add_entry(entry, names + at, p->xvalue, (size_t)bytes);
        at += length + 1;
    }
    if (changed_cwd && fchdir(p->root)) { result = -1; error = errno; }
    if (result) errno = error;
    return result;
}

static const char *link_target(struct packer *p, const struct stat *st, const char *path, int *error)
{
    if (st->st_nlink < 2) return NULL;
    for (unsigned i = 0; i < p->link_count; ++i)
        if (p->links[i].device == st->st_dev && p->links[i].inode == st->st_ino)
            return p->links[i].path;
    if (p->link_count == PV_MAX_LINKS) { *error = EFBIG; return NULL; }
    char *name = strdup(path);
    if (!name) { *error = ENOMEM; return NULL; }
    p->links[p->link_count++] = (struct hardlink){st->st_dev, st->st_ino, name};
    return NULL;
}

static bool same_file(const struct stat *a, const struct stat *b)
{
    if (a->st_dev != b->st_dev || a->st_ino != b->st_ino || a->st_size != b->st_size ||
        a->st_uid != b->st_uid || a->st_gid != b->st_gid || a->st_mode != b->st_mode)
        return false;
#ifdef __APPLE__
    return a->st_mtimespec.tv_sec == b->st_mtimespec.tv_sec && a->st_mtimespec.tv_nsec == b->st_mtimespec.tv_nsec &&
        a->st_ctimespec.tv_sec == b->st_ctimespec.tv_sec && a->st_ctimespec.tv_nsec == b->st_ctimespec.tv_nsec;
#else
    return a->st_mtim.tv_sec == b->st_mtim.tv_sec && a->st_mtim.tv_nsec == b->st_mtim.tv_nsec &&
        a->st_ctim.tv_sec == b->st_ctim.tv_sec && a->st_ctim.tv_nsec == b->st_ctim.tv_nsec;
#endif
}

static int pack_directory(struct packer *, int, const char *, unsigned);

static int pack_entry(struct packer *p, int parent, const char *name, const char *path, unsigned depth)
{
    struct stat st, opened;
    if (pv_deadline(p->io)) return -1;
    if (fstatat(parent, name, &st, AT_SYMLINK_NOFOLLOW)) return errno == ENOENT ? 0 : -1;
    if (!S_ISDIR(st.st_mode) && !S_ISREG(st.st_mode) && !S_ISLNK(st.st_mode)) return 0;
    if (++p->stats.entries > PV_MAX_ENTRIES || depth > PV_MAX_DEPTH) { errno = EFBIG; return -1; }
    p->metadata += strlen(path);
    if (p->metadata > PV_MAX_METADATA) { errno = EFBIG; return -1; }
    int fd = -1, result = -1, error = EIO;
    struct archive_entry *entry = archive_entry_new();
    if (!entry) { errno = ENOMEM; return -1; }
    archive_entry_copy_stat(entry, &st);
    archive_entry_set_pathname(entry, path);
#ifdef __APPLE__
    archive_entry_set_fflags(entry, st.st_flags & PV_FLAGS_KEPT, 0);
#else
    archive_entry_set_fflags(entry, 0, 0);
#endif
    bool regular_data = false;
    if (S_ISREG(st.st_mode)) {
        int link_error = 0;
        const char *target = link_target(p, &st, path, &link_error);
        if (link_error) { error = link_error; goto done; }
        if (target) {
            archive_entry_set_hardlink(entry, target);
            archive_entry_set_size(entry, 0);
        } else {
            if (st.st_size < 0 || (uint64_t)st.st_size > PV_MAX_FILE_BYTES - p->stats.file_bytes) {
                error = EFBIG; goto done;
            }
            p->stats.file_bytes += (uint64_t)st.st_size;
            fd = openat(parent, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
            if (fd < 0) { error = errno; goto done; }
            if (fstat(fd, &opened) || !same_file(&st, &opened)) { error = EAGAIN; goto done; }
            regular_data = true;
        }
    } else if (S_ISDIR(st.st_mode)) {
        archive_entry_set_size(entry, 0);
        fd = openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) { error = errno; goto done; }
        if (fstat(fd, &opened) || st.st_dev != opened.st_dev || st.st_ino != opened.st_ino) { error = EAGAIN; goto done; }
    } else {
        char target[PV_MAX_PATH];
        ssize_t size = readlinkat(parent, name, target, sizeof(target) - 1);
        if (size <= 0 || size == (ssize_t)sizeof(target) - 1) { error = EFBIG; goto done; }
        target[size] = 0;
        archive_entry_set_symlink(entry, target);
        archive_entry_set_size(entry, 0);
    }
    if (add_xattrs(p, entry, fd, parent, name)) { error = errno; goto done; }
    if (archive_write_header(p->archive, entry) != ARCHIVE_OK) goto done;
    if (regular_data) {
        uint64_t left = (uint64_t)st.st_size;
        while (left) {
            if (pv_deadline(p->io)) { error = errno; goto done; }
            size_t want = left > sizeof(p->buffer) ? sizeof(p->buffer) : (size_t)left;
            ssize_t got = read(fd, p->buffer, want);
            if (got < 0 && errno == EINTR) continue;
            if (got <= 0) { error = got < 0 ? errno : EAGAIN; goto done; }
            size_t at = 0;
            while (at < (size_t)got) {
                la_ssize_t written = archive_write_data(p->archive, p->buffer + at, (size_t)got - at);
                if (written <= 0) goto done;
                at += (size_t)written;
            }
            left -= (uint64_t)got;
        }
        if (fstat(fd, &opened) || !same_file(&st, &opened)) { error = EAGAIN; goto done; }
    }
    if (archive_write_finish_entry(p->archive) != ARCHIVE_OK) goto done;
    if (S_ISDIR(st.st_mode) && st.st_dev == p->device && !volatile_directory(path) &&
        pack_directory(p, fd, path, depth)) { error = errno; goto done; }
    result = 0;
done:
    if (fd >= 0) close(fd);
    archive_entry_free(entry);
    if (result) {
        fprintf(stderr, "PearlVar: archive entry failed errno=%d path=%s\n", error, path);
        errno = error;
    }
    return result;
}

static int pack_directory(struct packer *p, int fd, const char *prefix, unsigned depth)
{
    int duplicate = dup(fd);
    if (duplicate < 0) return -1;
    DIR *directory = fdopendir(duplicate);
    if (!directory) { close(duplicate); return -1; }
    int result = 0, error = 0;
    struct dirent *item;
    while (true) {
        errno = 0;
        item = readdir(directory);
        if (!item) { if (errno) { result = -1; error = errno; } break; }
        if (!strcmp(item->d_name, ".") || !strcmp(item->d_name, "..")) continue;
        size_t prefix_length = strlen(prefix), length = strlen(item->d_name);
        if (!length || length > 255 || prefix_length + length + (prefix_length != 0) >= PV_MAX_PATH) {
            result = -1; error = ENAMETOOLONG; break;
        }
        char path[PV_MAX_PATH];
        memcpy(path, prefix, prefix_length);
        size_t at = prefix_length;
        if (at) path[at++] = '/';
        memcpy(path + at, item->d_name, length + 1);
        if (pack_entry(p, fd, item->d_name, path, depth + 1)) { result = -1; error = errno; break; }
    }
    closedir(directory);
    if (result) errno = error;
    return result;
}

int pv_pack(const char *root, struct pv_io *io, struct pv_stats *stats)
{
    if (!io || !io->append || io->limit < 96 || io->limit > PV_MAX_PAYLOAD) { errno = EINVAL; return -1; }
    int cwd = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    struct packer *p = calloc(1, sizeof(*p));
    if (cwd < 0 || !p) { if (cwd >= 0) close(cwd); free(p); errno = ENOMEM; return -1; }
    p->root = -1;
    p->io = io;
    p->links = calloc(PV_MAX_LINKS, sizeof(*p->links));
    p->archive = archive_write_new();
    p->root = open(root, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    int result = -1, error = EIO;
    struct stat st;
    if (!p->links || !p->archive || p->root < 0 || fstat(p->root, &st) || fchdir(p->root)) { error = errno; goto done; }
    p->device = st.st_dev;
    io->bytes = 0;
    pv_sha_init(&p->sha);
    unsigned char header[32] = {0};
    memcpy(header, "PVARTAR1", 8);
    le32(header + 8, 1); le32(header + 12, sizeof(header)); le64(header + 16, (uint64_t)time(NULL));
    if (emit(p, header, sizeof(header))) { error = errno; goto done; }
    if (archive_write_set_format_pax_restricted(p->archive) != ARCHIVE_OK ||
        archive_write_set_options(p->archive, "hdrcharset=BINARY,xattrheader=LIBARCHIVE") != ARCHIVE_OK ||
        archive_write_set_bytes_per_block(p->archive, PV_CHUNK) != ARCHIVE_OK ||
        archive_write_set_bytes_in_last_block(p->archive, 1) != ARCHIVE_OK ||
        archive_write_open(p->archive, p, NULL, write_archive, NULL) != ARCHIVE_OK) goto done;
    fprintf(stderr, "PearlVar: archive format ready; walking RAM var\n");
    if (pack_directory(p, p->root, "", 0)) { error = errno; goto done; }
    if (archive_write_close(p->archive) != ARCHIVE_OK) goto done;
    p->stats.tar_bytes = io->bytes - sizeof(header);
    if (p->stats.tar_bytes % 512 || io->limit - io->bytes < 64) { error = EFBIG; goto done; }
    unsigned char footer[64] = {0};
    memcpy(footer, "PVAREND1", 8);
    le64(footer + 8, p->stats.tar_bytes); le64(footer + 16, p->stats.entries); le64(footer + 24, p->stats.file_bytes);
    pv_sha_update(&p->sha, footer, 32);
    pv_sha_final(&p->sha, footer + 32);
    if (pv_deadline(io) || io->append(io->context, footer, sizeof(footer))) { error = errno; goto done; }
    io->bytes += sizeof(footer);
    if (stats) *stats = p->stats;
    result = 0;
done:
    if (p->archive) archive_write_free(p->archive);
    for (unsigned i = 0; i < p->link_count; ++i) free(p->links[i].path);
    free(p->links);
    if (p->root >= 0) close(p->root);
    if (fchdir(cwd) && !result) { result = -1; error = errno; }
    close(cwd);
    free(p);
    if (result) errno = error;
    return result;
}
