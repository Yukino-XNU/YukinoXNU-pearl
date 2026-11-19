#include "var.h"
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach/mach_time.h>
#endif

double pv_now(void)
{
#ifdef __APPLE__
    mach_timebase_info_data_t scale = {0};
    if (mach_timebase_info(&scale) != KERN_SUCCESS || !scale.numer || !scale.denom) {
        errno = EPROTO;
        return -1;
    }
    /* The store budget uses uptime; it does not require a calendar/RTC clock. */
    return (double)mach_absolute_time() * (double)scale.numer / (double)scale.denom / 1000000000.0;
#else
    struct timespec time;
    if (clock_gettime(CLOCK_MONOTONIC, &time)) return -1;
    if (time.tv_sec < 0 || time.tv_nsec < 0 || time.tv_nsec >= 1000000000) {
        errno = EPROTO;
        return -1;
    }
    return (double)time.tv_sec + (double)time.tv_nsec / 1000000000.0;
#endif
}
int pv_deadline(struct pv_io *io)
{
    if (!io->deadline) return 0;
    double now = pv_now();
    if (now < 0) return -1;
    if (now > io->deadline) { errno = ETIMEDOUT; return -1; }
    return 0;
}

struct file_io { int fd; struct stat identity; uint64_t written; };

static bool unchanged(const struct stat *a, const struct stat *b)
{
    if (a->st_dev != b->st_dev || a->st_ino != b->st_ino || a->st_size != b->st_size) return false;
#ifdef __APPLE__
    return a->st_mtimespec.tv_sec == b->st_mtimespec.tv_sec && a->st_mtimespec.tv_nsec == b->st_mtimespec.tv_nsec &&
        a->st_ctimespec.tv_sec == b->st_ctimespec.tv_sec && a->st_ctimespec.tv_nsec == b->st_ctimespec.tv_nsec;
#else
    return a->st_mtim.tv_sec == b->st_mtim.tv_sec && a->st_mtim.tv_nsec == b->st_mtim.tv_nsec &&
        a->st_ctim.tv_sec == b->st_ctim.tv_sec && a->st_ctim.tv_nsec == b->st_ctim.tv_nsec;
#endif
}
static int file_read(void *context, uint64_t offset, void *buffer, size_t size)
{
    struct file_io *file = context;
    struct stat current;
    if (fstat(file->fd, &current) || !unchanged(&file->identity, &current)) { errno = EAGAIN; return -1; }
    size_t done = 0;
    while (done < size) {
        ssize_t bytes = pread(file->fd, (char *)buffer + done, size - done, (off_t)(offset + done));
        if (bytes < 0 && errno == EINTR) continue;
        if (bytes <= 0) { if (!bytes) errno = EIO; return -1; }
        done += (size_t)bytes;
    }
    return 0;
}
static int file_append(void *context, const void *buffer, size_t size)
{
    struct file_io *file = context;
    if (size > PV_MAX_PAYLOAD - file->written) { errno = EFBIG; return -1; }
    size_t done = 0;
    while (done < size) {
        ssize_t bytes = write(file->fd, (const char *)buffer + done, size - done);
        if (bytes < 0 && errno == EINTR) continue;
        if (bytes <= 0) { if (!bytes) errno = EIO; return -1; }
        done += (size_t)bytes;
    }
    file->written += size;
    return 0;
}
static int open_input(const char *path, struct file_io *file, struct pv_io *io)
{
    double now = pv_now();
    if (now < 0) return -1;
    file->fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (file->fd < 0) return -1;
    if (fstat(file->fd, &file->identity) || !S_ISREG(file->identity.st_mode) || file->identity.st_size < 0 ||
        (uint64_t)file->identity.st_size > PV_MAX_PAYLOAD) { close(file->fd); errno = EINVAL; return -1; }
    *io = (struct pv_io){.context = file, .read_at = file_read, .bytes = (uint64_t)file->identity.st_size,
        .limit = PV_MAX_PAYLOAD, .deadline = now + 90};
    return 0;
}
int pv_seed(const char *root, const char *path, struct pv_stats *stats)
{
    struct file_io file = {0};
    struct pv_io io;
    if (open_input(path, &file, &io)) return -1;
    int result = pv_seed_io(root, &io, stats), error = errno;
    close(file.fd);
    if (result) errno = error;
    return result;
}
int pv_file_restore(const char *root, const char *path, bool replace, struct pv_stats *stats)
{
    struct file_io file = {0};
    struct pv_io io;
    if (open_input(path, &file, &io)) return -1;
    int result = pv_restore(root, &io, replace, stats), error = errno;
    close(file.fd);
    if (result) errno = error;
    return result;
}
int pv_file_save(const char *root, const char *path, struct pv_stats *stats)
{
    double now = pv_now();
    if (now < 0) return -1;
    struct file_io file = {.fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600)};
    if (file.fd < 0) return -1;
    struct pv_io io = {.context = &file, .append = file_append, .limit = PV_MAX_PAYLOAD, .deadline = now + PV_DEADLINE_SECONDS};
    int result = pv_pack(root, &io, stats), error = errno;
    if (!result && fsync(file.fd)) { result = -1; error = errno; }
    close(file.fd);
    /* This helper is used for host fixtures, never for the on-device store. */
    if (result) { unlink(path); errno = error; }
    return result;
}
