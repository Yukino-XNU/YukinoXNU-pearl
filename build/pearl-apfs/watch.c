#include "var.h"
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t stopping;
static void stop_handler(int signal) { (void)signal; stopping = 1; }

static int set_int(const char *name, int value)
{ return pv_sysctl(name, NULL, NULL, &value, sizeof(value)); }
static int get_int(const char *name, int *value)
{
    size_t length = sizeof(*value);
    if (pv_sysctl(name, value, &length, NULL, 0)) return -1;
    if (length != sizeof(*value)) { errno = EPROTO; return -1; }
    return 0;
}
static int save_now(const char *root, const char *reason)
{
    fprintf(stderr, "PearlVar: %s start budget=%ds\n", reason, PV_DEADLINE_SECONDS);
    struct pv_stats stats;
    int result = pv_store_save(root, &stats), error = errno;
    if (result)
        fprintf(stderr, "PearlVar: %s save failed: %s; previous committed slot retained\n", reason, strerror(error));
    else
        fprintf(stderr, "PearlVar: %s committed entries=%llu file_bytes=%llu tar_bytes=%llu\n", reason,
            (unsigned long long)stats.entries, (unsigned long long)stats.file_bytes, (unsigned long long)stats.tar_bytes);
    if (result) errno = error;
    return result;
}

int pv_watch_root(const char *root, unsigned interval)
{
    if (interval < 15 || interval > 3600) { errno = EINVAL; return -1; }
    stopping = 0;
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_handler = stop_handler;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGTERM, &action, NULL) || sigaction(SIGINT, &action, NULL)) return -1;
    int identity = (int)getpid();
    if (set_int(PV_SAVER_SYSCTL, identity)) return -1;
    fprintf(stderr, "PearlVar: saver pid=%d ready interval=%u shutdown budget=30s save budget=%ds\n",
        identity, interval, PV_DEADLINE_SECONDS);
    /* Save soon after launchd starts, then periodically; poll requests every second. */
    int result = 0, error = 0;
    fprintf(stderr, "PearlVar: watch clock query start\n");
    double now = pv_now(), next = now + 10;
    if (now < 0) { result = -1; error = errno; goto done; }
    fprintf(stderr, "PearlVar: watch clock=%.6f next=%.6f\n", now, next);
    unsigned traced_polls = 0;
    while (!stopping) {
        int state;
        bool trace = traced_polls++ < 2;
        if (trace) fprintf(stderr, "PearlVar: watch state query start\n");
        if (get_int(PV_SAVE_SYSCTL, &state)) { result = -1; error = errno; break; }
        if (trace) fprintf(stderr, "PearlVar: watch state=%d\n", state);
        double current = pv_now();
        if (current < 0 || current < now) {
            result = -1; error = current < 0 ? errno : EPROTO; break;
        }
        now = current;
        if (state == PV_SAVE_WANTED) {
            int saved = save_now(root, "shutdown");
            if (set_int(PV_SAVE_SYSCTL, saved ? PV_SAVE_FAILED : PV_SAVE_DONE))
                fprintf(stderr, "PearlVar: shutdown acknowledgement failed: %s\n", strerror(errno));
            now = pv_now();
            if (now < 0) { result = -1; error = errno; break; }
            next = now + interval;
        } else if (now >= next) {
            (void)save_now(root, "periodic");
            now = pv_now();
            if (now < 0) { result = -1; error = errno; break; }
            next = now + interval;
        }
        struct timespec pause = {1, 0};
        if (trace) fprintf(stderr, "PearlVar: watch sleep start\n");
        int slept;
        do { slept = nanosleep(&pause, &pause); } while (!stopping && slept && errno == EINTR);
        if (slept && errno != EINTR) { result = -1; error = errno; break; }
        if (trace) fprintf(stderr, "PearlVar: watch sleep complete\n");
    }
    if (stopping && save_now(root, "SIGTERM")) { result = -1; error = errno; }
done:
    if (set_int(PV_SAVER_SYSCTL, 0) && !result) { result = -1; error = errno; }
    if (result) {
        fprintf(stderr, "PearlVar: watch stopped errno=%d\n", error);
        errno = error;
    }
    return result;
}

int pv_watch(unsigned interval) { return pv_watch_root(PV_ROOT, interval); }
