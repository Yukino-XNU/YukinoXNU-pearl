/* Bounded fatal diagnostics for the selected bring-up services. */
#import <Foundation/Foundation.h>
#include <assert.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int output = -1;
static bool selected;
static NSUncaughtExceptionHandler *previous_exception;
static void (*original_assert)(const char *, const char *, int, const char *);

static void report(const char *format, ...) __attribute__((format(printf, 1, 2)));
static void report(const char *format, ...)
{
    if (output < 0) return;
    char buffer[1536];
    va_list args; va_start(args, format);
    int count = vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);
    if (count > 0) {
        size_t size = (size_t)count < sizeof(buffer) ? (size_t)count : sizeof(buffer) - 1;
        (void)write(output, buffer, size);
    }
}

static void fatal_exception(NSException *exception)
{
    @try {
        report("PearlStartup: uncaught process=%s name=%.256s reason=%.1024s\n",
               getprogname(), exception.name.UTF8String ?: "?", exception.reason.UTF8String ?: "?");
        NSArray<NSNumber *> *frames = exception.callStackReturnAddresses;
        NSUInteger count = MIN(frames.count, (NSUInteger)16);
        for (NSUInteger i = 0; i < count; ++i)
            report("PearlStartup: exception frame=%lu pc=%llx\n", (unsigned long)i,
                   (unsigned long long)frames[i].unsignedLongLongValue);
    } @catch (__unused NSException *logging_error) {
        report("PearlStartup: exception diagnostics unavailable\n");
    }
    if (previous_exception && previous_exception != fatal_exception)
        previous_exception(exception);
    /* Returning leaves Foundation's original uncaught-exception termination intact. */
}

__attribute__((noreturn)) static void traced_assert(const char *function, const char *file,
                                                  int line, const char *assertion)
{
    if (selected)
        report("PearlStartup: assertion process=%s function=%.256s file=%.512s line=%d expression=%.512s\n",
               getprogname(), function ?: "?", file ?: "?", line, assertion ?: "?");
    if (original_assert) original_assert(function, file, line, assertion);
    abort();
}

__attribute__((used, section("__DATA,__interpose")))
static const struct { const void *replacement, *original; } assertion_interpose = {
    (const void *)traced_assert, (const void *)__assert_rtn
};

__attribute__((constructor)) static void startup_trace(void)
{
    original_assert = (void (*)(const char *, const char *, int, const char *))dlsym(RTLD_NEXT, "__assert_rtn");
    const char *name = getprogname();
    selected = name && (!strcmp(name, "backboardd") || !strcmp(name, "lsd") ||
                        !strcmp(name, "pearl-system-apps"));
    if (!selected) return;
    output = open("/dev/console", O_WRONLY | O_NOCTTY | O_CLOEXEC);
    if (output < 0) output = STDERR_FILENO;
    previous_exception = NSGetUncaughtExceptionHandler();
    NSSetUncaughtExceptionHandler(fatal_exception);
    report("PearlStartup: loaded process=%s pid=%d assert_target=%s\n", name, getpid(),
           original_assert ? "resolved" : "unavailable");
}
