/*
 * Xaga-style PID 1 /sbin/launchd wrapper for Pearl's split RO-APFS + RW-HFSX root.
 *
 * Mounts the writable HFSX data slice (/dev/yukino1, or var_hfs=DEV) onto
 * /private/var with VNOVAL uid/gid/mask (preserving volume ownership and modes,
 * per hakios-xaga Trial794), ensures /private/var is mode 0755, and execs the
 * byte-identical original Apple launchd at /usr/libexec/pearl-original/launchd.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

extern char **environ;
#define ORIGINAL_LAUNCHD "/usr/libexec/pearl-original/launchd"
#define VAR_MOUNTPOINT   "/private/var"

static int failure(const char *operation)
{
    fprintf(stderr, "PearlInit: %s failed: errno=%d (%s); original launchd not started\n",
            operation, errno, strerror(errno));
    fflush(stderr);
    return 127;
}

static const char *boot_arg_value(const char *name, char *out, size_t out_size)
{
    char args[1024];
    size_t len = sizeof(args) - 1;
    size_t n = strlen(name);
    if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) != 0)
        return NULL;
    args[len < sizeof(args) ? len : sizeof(args) - 1] = '\0';
    for (char *p = args; *p;) {
        while (*p == ' ') p++;
        if (strncmp(p, name, n) == 0 && p[n] == '=') {
            size_t i = 0;
            for (p += n + 1; *p && *p != ' ' && i + 1 < out_size; p++)
                out[i++] = *p;
            out[i] = '\0';
            return out;
        }
        while (*p && *p != ' ') p++;
    }
    return NULL;
}

int main(int argc, char **argv)
{
    if (getpid() != 1 || geteuid() != 0) {
        errno = EPERM;
        return failure("PID1/root check");
    }
    int console = open("/dev/console", O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (console >= 0) {
        for (int i = 0; i < 3; ++i)
            if (console != i) (void)dup2(console, i);
        if (console > 2) close(console);
    }

    struct stat st;
    if (lstat(VAR_MOUNTPOINT, &st) != 0 || !S_ISDIR(st.st_mode)) {
        errno = ENOTDIR;
        return failure("var mountpoint");
    }

    struct statfs fs;
    if (statfs(VAR_MOUNTPOINT, &fs) != 0)
        return failure("var statfs");

    if (strcmp(fs.f_fstypename, "hfs") != 0) {
        char argbuf[64];
        const char *devname = boot_arg_value("var_hfs", argbuf, sizeof(argbuf));
        if (!devname || !devname[0])
            devname = "yukino1";
        char devpath[96];
        snprintf(devpath, sizeof(devpath), "/dev/%s", devname);

        for (int tries = 0; tries < 50 && stat(devpath, &st) != 0; ++tries)
            usleep(100000);
        if (stat(devpath, &st) != 0)
            return failure("var block device lookup");

        /* struct hfs_mount_args (bsd/hfs/hfs_mount.h); VNOVAL (-1) keeps HFSX ownership/modes. */
        struct {
            const char *fspec;
            uint32_t uid, gid;
            uint16_t mask, pad;
            uint32_t encoding;
            int tz[2];
            int flags, journal_tbuffer_size, journal_flags, journal_disable;
        } hfs_args;
        memset(&hfs_args, 0, sizeof(hfs_args));
        hfs_args.fspec = devpath;
        hfs_args.uid = (uint32_t)-1;
        hfs_args.gid = (uint32_t)-1;
        hfs_args.mask = (uint16_t)-1;
        hfs_args.pad = (uint16_t)-1;

        fprintf(stderr, "PearlInit: APFS root read-only; mounting writable HFS %s on %s\n",
                devpath, VAR_MOUNTPOINT);
        fflush(stderr);
        if (mount("hfs", VAR_MOUNTPOINT, 0, &hfs_args) != 0)
            return failure("hfs mount /private/var");
        if (statfs(VAR_MOUNTPOINT, &fs) != 0 || strcmp(fs.f_fstypename, "hfs") != 0) {
            errno = ENODEV;
            return failure("hfs mount confirmation");
        }
        if (fs.f_flags & MNT_RDONLY) {
            errno = EROFS;
            return failure("hfs writable confirmation");
        }
        if (chmod(VAR_MOUNTPOINT, 0755) != 0) {
            fprintf(stderr, "PearlInit: warning: chmod 0755 %s failed: %s\n",
                    VAR_MOUNTPOINT, strerror(errno));
        }
        fprintf(stderr, "PearlInit: /private/var mounted writable HFS (%s, blocks=%llu)\n",
                devpath, (unsigned long long)fs.f_blocks);
    }

    fprintf(stderr, "PearlInit: exec unchanged %s\n", ORIGINAL_LAUNCHD);
    fflush(stderr);
    char *fallback[] = { "launchd", NULL };
    execve(ORIGINAL_LAUNCHD, argc > 0 ? argv : fallback, environ);
    return failure("original launchd exec");
}
