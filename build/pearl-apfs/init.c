/* The new /sbin/launchd wrapper; the original executable remains byte-identical. */
#include "var.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

extern char **environ;
#define ORIGINAL_LAUNCHD "/usr/libexec/pearl-original/launchd"

static int failure(const char *operation)
{
    fprintf(stderr, "PearlInit: %s failed: %s; original launchd not started\n", operation, strerror(errno));
    return 127;
}

int main(int argc, char **argv)
{
    if (getpid() != 1 || geteuid() != 0) { errno = EPERM; return failure("PID1/root check"); }
    int console = open("/dev/console", O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (console >= 0) {
        for (int i = 0; i < 3; ++i) if (console != i) (void)dup2(console, i);
        if (console > 2) close(console);
    }
    fprintf(stderr, "PearlInit: APFS root remains read-only; preparing RAM var\n");
    struct stat st;
    if (lstat(PV_ROOT, &st) || !S_ISDIR(st.st_mode)) { errno = ENOTDIR; return failure("var mountpoint"); }
    struct statfs fs;
    if (statfs(PV_ROOT, &fs)) return failure("var statfs");
    if (strcmp(fs.f_fstypename, "ramfs") && mount("ramfs", PV_ROOT, MNT_NOSUID | MNT_NODEV, NULL))
        return failure("ramfs mount");
    if (statfs(PV_ROOT, &fs) || strcmp(fs.f_fstypename, "ramfs")) { errno = ENODEV; return failure("ramfs confirmation"); }
    struct pv_stats seed;
    if (pv_seed(PV_ROOT, PV_SEED, &seed)) return failure("seed validation/extraction");
    fprintf(stderr, "PearlInit: seed entries=%llu file_bytes=%llu\n",
        (unsigned long long)seed.entries, (unsigned long long)seed.file_bytes);
    struct pv_stats restored;
    int status = pv_store_restore(PV_ROOT, &restored);
    if (status < 0) return failure("store validation/restoration");
    if (status == 1) fprintf(stderr, "PearlInit: store empty; seed retained\n");
    else fprintf(stderr, "PearlInit: restored entries=%llu file_bytes=%llu\n",
        (unsigned long long)restored.entries, (unsigned long long)restored.file_bytes);
    fprintf(stderr, "PearlInit: exec unchanged %s\n", ORIGINAL_LAUNCHD);
    char *fallback[] = {"launchd", NULL};
    execve(ORIGINAL_LAUNCHD, argc > 0 ? argv : fallback, environ);
    return failure("original launchd exec");
}
