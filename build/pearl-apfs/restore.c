/* Verify the complete envelope and tar before changing the new RAM filesystem. */
#include "var.h"
#include "sha.h"
#include "archive_compat.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

struct tar_source {
    struct pv_io *io;
    uint64_t begin, length, position;
    unsigned char buffer[PV_CHUNK];
    unsigned char output[PV_CHUNK];
};
struct name_record { char *name; mode_t kind; };
struct name_index { struct name_record *records; uint64_t metadata; unsigned entries; };
#define INDEX_SLOTS (PV_MAX_ENTRIES * 2U)

static uint32_t from32(const unsigned char *p)
{ uint32_t n = 0; for (unsigned i = 0; i < 4; ++i) n |= (uint32_t)p[i] << (8 * i); return n; }
static uint64_t from64(const unsigned char *p)
{ uint64_t n = 0; for (unsigned i = 0; i < 8; ++i) n |= (uint64_t)p[i] << (8 * i); return n; }

static int input(struct pv_io *io, uint64_t offset, void *buffer, size_t size)
{
    if (pv_deadline(io)) return -1;
    if (offset > io->bytes || size > io->bytes - offset) { errno = EINVAL; return -1; }
    return io->read_at(io->context, offset, buffer, size);
}

static bool zeroes(const unsigned char *p, size_t n)
{ for (size_t i = 0; i < n; ++i) if (p[i]) return false; return true; }

static int octal(const unsigned char *p, size_t n, uint64_t *number)
{
    uint64_t value = 0;
    size_t at = 0;
    while (at < n && p[at] == ' ') ++at;
    while (at < n && p[at] >= '0' && p[at] <= '7') {
        if (value > (UINT64_MAX - 7) / 8) return -1;
        value = value * 8 + (p[at++] - '0');
    }
    for (; at < n; ++at) if (p[at] && p[at] != ' ') return -1;
    *number = value;
    return 0;
}

/* Reject compressed/GNU/sparse/device archives and large PAX allocations before
 * letting libarchive parse them. Only the formats produced by our seed/writer. */
static int raw_tar_check(struct pv_io *io, uint64_t begin, uint64_t length)
{
    if (length < 1024 || length % 512) { errno = EINVAL; return -1; }
    unsigned char header[512];
    uint64_t position = 0, physical_entries = 0;
    unsigned end_blocks = 0;
    while (position < length) {
        if (input(io, begin + position, header, sizeof(header))) return -1;
        position += sizeof(header);
        if (zeroes(header, sizeof(header))) { ++end_blocks; continue; }
        if (end_blocks || ++physical_entries > (uint64_t)PV_MAX_ENTRIES * 2 + 4 ||
            memcmp(header + 257, "ustar", 5)) { errno = EINVAL; return -1; }
        uint64_t size, stored, sum = 0;
        if (octal(header + 124, 12, &size) || octal(header + 148, 8, &stored)) { errno = EINVAL; return -1; }
        for (unsigned i = 0; i < 512; ++i) sum += i >= 148 && i < 156 ? ' ' : header[i];
        if (stored != sum) { errno = EINVAL; return -1; }
        unsigned char kind = header[156];
        if (kind != 0 && kind != '0' && kind != '1' && kind != '2' && kind != '5' && kind != 'x') {
            errno = EINVAL; return -1;
        }
        if ((kind == 'x' && size > (1U << 20)) ||
            ((kind == 0 || kind == '0') && size > PV_MAX_FILE_BYTES) ||
            ((kind == '1' || kind == '2' || kind == '5') && size)) { errno = EFBIG; return -1; }
        if (size > length - position) { errno = EINVAL; return -1; }
        uint64_t padded = (size + 511) & ~511ULL;
        if (padded > length - position) { errno = EINVAL; return -1; }
        position += padded;
    }
    if (end_blocks < 2) { errno = EINVAL; return -1; }
    return 0;
}

static int canonical_path(const char *path, bool directory, char output[PV_MAX_PATH])
{
    if (!path) { errno = EINVAL; return -1; }
    size_t length = strnlen(path, PV_MAX_PATH);
    if (!length || length >= PV_MAX_PATH || path[0] == '/') { errno = EINVAL; return -1; }
    if (directory) while (length && path[length - 1] == '/') --length;
    if (!length) { errno = EINVAL; return -1; }
    unsigned depth = 0;
    for (size_t at = 0; at < length;) {
        size_t start = at;
        while (at < length && path[at] != '/') ++at;
        size_t component = at - start;
        if (!component || component > 255 || (++depth > PV_MAX_DEPTH) ||
            (component == 1 && path[start] == '.') ||
            (component == 2 && path[start] == '.' && path[start + 1] == '.')) { errno = EINVAL; return -1; }
        if (at < length && ++at == length) { errno = EINVAL; return -1; }
    }
    memcpy(output, path, length);
    output[length] = 0;
    return 0;
}

static unsigned name_hash(const char *name)
{
    uint32_t hash = 2166136261U;
    for (; *name; ++name) hash = (hash ^ (unsigned char)*name) * 16777619U;
    return hash & (INDEX_SLOTS - 1);
}
static struct name_record *name_lookup(struct name_index *index, const char *name)
{
    unsigned at = name_hash(name);
    for (unsigned i = 0; i < INDEX_SLOTS; ++i) {
        struct name_record *r = &index->records[at];
        if (!r->name || !strcmp(r->name, name)) return r;
        at = (at + 1) & (INDEX_SLOTS - 1);
    }
    return NULL;
}
static int add_name(struct name_index *index, const char *path, mode_t kind)
{
    struct name_record *record = name_lookup(index, path);
    if (!record || record->name || ++index->entries > PV_MAX_ENTRIES) { errno = EINVAL; return -1; }
    char parent[PV_MAX_PATH];
    strcpy(parent, path);
    char *last = strrchr(parent, '/');
    if (last) {
        *last = 0;
        struct name_record *ancestor = name_lookup(index, parent);
        if (!ancestor || !ancestor->name || ancestor->kind != S_IFDIR) { errno = EINVAL; return -1; }
    }
    index->metadata += strlen(path) + 1;
    if (index->metadata > PV_MAX_METADATA) { errno = EFBIG; return -1; }
    record->name = strdup(path);
    if (!record->name) return -1;
    record->kind = kind;
    return 0;
}

static la_ssize_t read_tar(struct archive *a, void *context, const void **data)
{
    struct tar_source *s = context;
    if (s->position == s->length) return 0;
    size_t bytes = s->length - s->position > sizeof(s->buffer) ? sizeof(s->buffer) : (size_t)(s->length - s->position);
    if (input(s->io, s->begin + s->position, s->buffer, bytes)) {
        archive_set_error(a, errno, "verified archive input failed");
        return -1;
    }
    s->position += bytes;
    *data = s->buffer;
    return (la_ssize_t)bytes;
}

static int check_entry(struct archive_entry *entry, struct name_index *index, struct pv_stats *stats)
{
    const char *hardlink = archive_entry_hardlink(entry), *symlink = archive_entry_symlink(entry);
    mode_t kind = archive_entry_filetype(entry);
    if (hardlink && kind == 0) kind = S_IFREG;
    char path[PV_MAX_PATH];
    if ((kind != S_IFREG && kind != S_IFDIR && kind != S_IFLNK) ||
        canonical_path(archive_entry_pathname(entry), kind == S_IFDIR, path) ||
        archive_entry_sparse_count(entry) || archive_entry_uid(entry) < 0 || archive_entry_gid(entry) < 0 ||
        archive_entry_uid(entry) > UINT32_MAX || archive_entry_gid(entry) > UINT32_MAX ||
        archive_entry_mtime_nsec(entry) < 0 || archive_entry_mtime_nsec(entry) >= 1000000000) {
        errno = EINVAL; return -1;
    }
    la_int64_t size = archive_entry_size(entry);
    if (size < 0 || (uint64_t)size > PV_MAX_FILE_BYTES - stats->file_bytes ||
        (kind != S_IFREG && size) || (hardlink && size)) { errno = EFBIG; return -1; }
    if (hardlink) {
        char target[PV_MAX_PATH];
        if (kind != S_IFREG || symlink || canonical_path(hardlink, false, target)) { errno = EINVAL; return -1; }
        struct name_record *first = name_lookup(index, target);
        if (!first || !first->name || first->kind != S_IFREG) { errno = EINVAL; return -1; }
    }
    if (kind == S_IFLNK && (!symlink || !*symlink || strnlen(symlink, PV_MAX_PATH) >= PV_MAX_PATH)) { errno = EINVAL; return -1; }
    if (kind != S_IFLNK && symlink) { errno = EINVAL; return -1; }
    if (add_name(index, path, kind)) return -1;
    unsigned attributes = 0;
    uint64_t packed = 0;
    const char *name;
    const void *value;
    size_t bytes;
    archive_entry_xattr_reset(entry);
    while (archive_entry_xattr_next(entry, &name, &value, &bytes) == ARCHIVE_OK) {
        (void)value;
        size_t length = name ? strnlen(name, 256) : 0;
        if (!length || length == 256 || bytes > PV_MAX_XATTR || ++attributes > 128) { errno = EFBIG; return -1; }
        packed += length + bytes;
        index->metadata += length + bytes;
        if (packed > PV_MAX_XPACK || index->metadata > PV_MAX_METADATA) { errno = EFBIG; return -1; }
    }
    unsigned long set, clear;
    archive_entry_fflags(entry, &set, &clear);
    if ((set | clear) & ~PV_FLAGS_KEPT) { errno = EINVAL; return -1; }
    archive_entry_set_fflags(entry, set, 0);
    archive_entry_set_pathname(entry, path);
    ++stats->entries;
    stats->file_bytes += (uint64_t)size;
    return 0;
}

static int tar_pass(struct pv_io *io, uint64_t begin, uint64_t length, bool extract, struct pv_stats *stats)
{
    struct tar_source *source = calloc(1, sizeof(*source));
    struct name_index index = {calloc(INDEX_SLOTS, sizeof(*index.records)), 0, 0};
    struct archive *reader = archive_read_new(), *disk = NULL;
    int result = -1, error = EIO;
    struct pv_stats actual = {0};
    if (!source || !index.records || !reader) { error = ENOMEM; goto done; }
    *source = (struct tar_source){.io = io, .begin = begin, .length = length};
    if (archive_read_support_filter_none(reader) != ARCHIVE_OK ||
        archive_read_support_format_tar(reader) != ARCHIVE_OK ||
        archive_read_open(reader, source, NULL, read_tar, NULL) != ARCHIVE_OK) goto done;
    if (extract) {
        disk = archive_write_disk_new();
        int options = ARCHIVE_EXTRACT_OWNER | ARCHIVE_EXTRACT_PERM | ARCHIVE_EXTRACT_TIME |
            ARCHIVE_EXTRACT_XATTR | ARCHIVE_EXTRACT_FFLAGS | ARCHIVE_EXTRACT_SECURE_SYMLINKS |
            ARCHIVE_EXTRACT_SECURE_NODOTDOT | ARCHIVE_EXTRACT_SECURE_NOABSOLUTEPATHS |
            ARCHIVE_EXTRACT_NO_AUTODIR | ARCHIVE_EXTRACT_NO_HFS_COMPRESSION | ARCHIVE_EXTRACT_SAFE_WRITES;
        if (!disk || archive_write_disk_set_options(disk, options) != ARCHIVE_OK) goto done;
    }
    struct archive_entry *entry;
    int status;
    while ((status = archive_read_next_header(reader, &entry)) == ARCHIVE_OK) {
        int format = archive_format(reader);
        if (format != ARCHIVE_FORMAT_TAR && format != ARCHIVE_FORMAT_TAR_USTAR &&
            format != ARCHIVE_FORMAT_TAR_PAX_INTERCHANGE && format != ARCHIVE_FORMAT_TAR_PAX_RESTRICTED) {
            error = EINVAL; goto done;
        }
        if (check_entry(entry, &index, &actual)) { error = errno; goto done; }
        if (!extract) {
            if (archive_read_data_skip(reader) != ARCHIVE_OK) goto done;
            continue;
        }
        if (archive_write_header(disk, entry) != ARCHIVE_OK) goto done;
        while (true) {
            la_ssize_t bytes = archive_read_data(reader, source->output, sizeof(source->output));
            if (bytes < 0) goto done;
            if (!bytes) break;
            size_t at = 0;
            while (at < (size_t)bytes) {
                la_ssize_t written = archive_write_data(disk, source->output + at, (size_t)bytes - at);
                if (written <= 0) goto done;
                at += (size_t)written;
            }
        }
        if (archive_write_finish_entry(disk) != ARCHIVE_OK) goto done;
    }
    if (status != ARCHIVE_EOF || (disk && archive_write_close(disk) != ARCHIVE_OK)) goto done;
    actual.tar_bytes = length;
    if (stats) *stats = actual;
    result = 0;
done:
    if (result && reader && archive_error_string(reader))
        fprintf(stderr, "PearlVar: archive: %s\n", archive_error_string(reader));
    if (result && disk && archive_error_string(disk))
        fprintf(stderr, "PearlVar: extract: %s\n", archive_error_string(disk));
    if (disk) archive_write_free(disk);
    if (reader) archive_read_free(reader);
    if (index.records) for (unsigned i = 0; i < INDEX_SLOTS; ++i) free(index.records[i].name);
    free(index.records); free(source);
    if (result) errno = error;
    return result;
}

static int clear_directory(int fd, unsigned depth, uint64_t *entries)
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
        if (++*entries > PV_MAX_ENTRIES || depth >= PV_MAX_DEPTH) { result = -1; error = EFBIG; break; }
        struct stat st;
        if (fstatat(fd, item->d_name, &st, AT_SYMLINK_NOFOLLOW)) { result = -1; error = errno; break; }
        int flags = 0;
        if (S_ISDIR(st.st_mode)) {
            int child = openat(fd, item->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (child < 0) { result = -1; error = errno; break; }
            if (clear_directory(child, depth + 1, entries)) { result = -1; error = errno; }
            close(child);
            if (result) break;
            flags = AT_REMOVEDIR;
        }
        if (unlinkat(fd, item->d_name, flags)) { result = -1; error = errno; break; }
        rewinddir(directory);
    }
    closedir(directory);
    if (result) errno = error;
    return result;
}

static int apply_tar(const char *root, struct pv_io *io, uint64_t begin, uint64_t length, bool replace, struct pv_stats *stats)
{
    int cwd = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    int directory = open(root, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (cwd < 0 || directory < 0) { if (cwd >= 0) close(cwd); if (directory >= 0) close(directory); return -1; }
    int result = -1, error = EIO;
    if (fchdir(directory)) { error = errno; goto done; }
    if (replace) {
        uint64_t entries = 0;
        if (clear_directory(directory, 0, &entries)) { error = errno; goto done; }
    }
    if (tar_pass(io, begin, length, true, stats)) { error = errno; goto done; }
    result = 0;
done:
    if (fchdir(cwd) && !result) { result = -1; error = errno; }
    close(directory); close(cwd);
    if (result) errno = error;
    return result;
}

int pv_restore(const char *root, struct pv_io *io, bool replace, struct pv_stats *stats)
{
    if (!io || !io->read_at || io->bytes < 1120 || io->bytes > PV_MAX_PAYLOAD) { errno = EINVAL; return -1; }
    unsigned char header[32], footer[64], digest[32], buffer[PV_CHUNK];
    if (input(io, 0, header, sizeof(header)) || input(io, io->bytes - sizeof(footer), footer, sizeof(footer))) return -1;
    if (memcmp(header, "PVARTAR1", 8) || from32(header + 8) != 1 || from32(header + 12) != sizeof(header) ||
        from64(header + 24) || memcmp(footer, "PVAREND1", 8)) { errno = EINVAL; return -1; }
    struct pv_stats expected = {from64(footer + 16), from64(footer + 24), from64(footer + 8)}, actual;
    if (expected.tar_bytes != io->bytes - sizeof(header) - sizeof(footer) ||
        expected.entries > PV_MAX_ENTRIES || expected.file_bytes > PV_MAX_FILE_BYTES) { errno = EFBIG; return -1; }
    pv_sha_context sha;
    pv_sha_init(&sha);
    for (uint64_t at = 0; at < io->bytes - 32;) {
        size_t bytes = io->bytes - 32 - at > sizeof(buffer) ? sizeof(buffer) : (size_t)(io->bytes - 32 - at);
        if (input(io, at, buffer, bytes)) return -1;
        pv_sha_update(&sha, buffer, bytes);
        at += bytes;
    }
    pv_sha_final(&sha, digest);
    if (memcmp(digest, footer + 32, sizeof(digest))) { errno = EINVAL; return -1; }
    if (raw_tar_check(io, sizeof(header), expected.tar_bytes) ||
        tar_pass(io, sizeof(header), expected.tar_bytes, false, &actual)) return -1;
    if (actual.entries != expected.entries || actual.file_bytes != expected.file_bytes) { errno = EINVAL; return -1; }
    return apply_tar(root, io, sizeof(header), expected.tar_bytes, replace, stats);
}

/* Seed uses the same strict tar checks without the persistence envelope. */
int pv_seed_io(const char *root, struct pv_io *io, struct pv_stats *stats)
{
    struct pv_stats checked;
    if (!io || !io->read_at || io->bytes > (8U << 20) || raw_tar_check(io, 0, io->bytes) ||
        tar_pass(io, 0, io->bytes, false, &checked)) return -1;
    return apply_tar(root, io, 0, io->bytes, false, stats);
}
