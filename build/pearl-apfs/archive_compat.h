/* Public libarchive ABI declarations used by this tool. The iOS SDK exports
 * these symbols but omits archive.h/archive_entry.h. See LICENSE.libarchive. */
#ifndef PEARL_ARCHIVE_COMPAT_H
#define PEARL_ARCHIVE_COMPAT_H
#include <stdint.h>
#include <stddef.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <time.h>

struct archive;
struct archive_entry;
typedef int64_t la_int64_t;
typedef ssize_t la_ssize_t;
typedef int archive_open_callback(struct archive *, void *);
typedef int archive_close_callback(struct archive *, void *);
typedef la_ssize_t archive_read_callback(struct archive *, void *, const void **);
typedef la_ssize_t archive_write_callback(struct archive *, void *, const void *, size_t);

#define ARCHIVE_OK 0
#define ARCHIVE_EOF 1
#define ARCHIVE_FORMAT_TAR 0x30000
#define ARCHIVE_FORMAT_TAR_USTAR 0x30001
#define ARCHIVE_FORMAT_TAR_PAX_INTERCHANGE 0x30002
#define ARCHIVE_FORMAT_TAR_PAX_RESTRICTED 0x30003
#define ARCHIVE_EXTRACT_OWNER 0x0001
#define ARCHIVE_EXTRACT_PERM 0x0002
#define ARCHIVE_EXTRACT_TIME 0x0004
#define ARCHIVE_EXTRACT_FFLAGS 0x0040
#define ARCHIVE_EXTRACT_XATTR 0x0080
#define ARCHIVE_EXTRACT_SECURE_SYMLINKS 0x0100
#define ARCHIVE_EXTRACT_SECURE_NODOTDOT 0x0200
#define ARCHIVE_EXTRACT_NO_AUTODIR 0x0400
#define ARCHIVE_EXTRACT_NO_HFS_COMPRESSION 0x4000
#define ARCHIVE_EXTRACT_SECURE_NOABSOLUTEPATHS 0x10000
#define ARCHIVE_EXTRACT_SAFE_WRITES 0x40000

struct archive *archive_read_new(void);
int archive_read_support_filter_none(struct archive *);
int archive_read_support_format_tar(struct archive *);
int archive_read_open(struct archive *, void *, archive_open_callback *, archive_read_callback *, archive_close_callback *);
int archive_read_next_header(struct archive *, struct archive_entry **);
la_ssize_t archive_read_data(struct archive *, void *, size_t);
int archive_read_data_skip(struct archive *);
int archive_read_free(struct archive *);
int archive_format(struct archive *);
const char *archive_error_string(struct archive *);
void archive_set_error(struct archive *, int, const char *, ...);
struct archive *archive_write_new(void);
int archive_write_set_format_pax_restricted(struct archive *);
int archive_write_set_options(struct archive *, const char *);
int archive_write_set_bytes_per_block(struct archive *, int);
int archive_write_set_bytes_in_last_block(struct archive *, int);
int archive_write_open(struct archive *, void *, archive_open_callback *, archive_write_callback *, archive_close_callback *);
int archive_write_header(struct archive *, struct archive_entry *);
la_ssize_t archive_write_data(struct archive *, const void *, size_t);
int archive_write_finish_entry(struct archive *);
int archive_write_close(struct archive *);
int archive_write_free(struct archive *);
struct archive *archive_write_disk_new(void);
int archive_write_disk_set_options(struct archive *, int);
struct archive_entry *archive_entry_new(void);
void archive_entry_free(struct archive_entry *);
void archive_entry_copy_stat(struct archive_entry *, const struct stat *);
void archive_entry_set_pathname(struct archive_entry *, const char *);
void archive_entry_set_symlink(struct archive_entry *, const char *);
void archive_entry_set_hardlink(struct archive_entry *, const char *);
void archive_entry_set_size(struct archive_entry *, la_int64_t);
void archive_entry_set_fflags(struct archive_entry *, unsigned long, unsigned long);
void archive_entry_fflags(struct archive_entry *, unsigned long *, unsigned long *);
const char *archive_entry_pathname(struct archive_entry *);
const char *archive_entry_symlink(struct archive_entry *);
const char *archive_entry_hardlink(struct archive_entry *);
mode_t archive_entry_filetype(struct archive_entry *);
mode_t archive_entry_mode(struct archive_entry *);
la_int64_t archive_entry_uid(struct archive_entry *);
la_int64_t archive_entry_gid(struct archive_entry *);
la_int64_t archive_entry_size(struct archive_entry *);
time_t archive_entry_mtime(struct archive_entry *);
long archive_entry_mtime_nsec(struct archive_entry *);
void archive_entry_xattr_add_entry(struct archive_entry *, const char *, const void *, size_t);
int archive_entry_xattr_reset(struct archive_entry *);
int archive_entry_xattr_next(struct archive_entry *, const char **, const void **, size_t *);
int archive_entry_sparse_count(struct archive_entry *);
#endif
