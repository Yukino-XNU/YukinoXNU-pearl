// SPDX-License-Identifier: MIT
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <mach/mach.h>
#include <fcntl.h>
#include <os/log.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <lk/mali_uapi.h>

static unsigned messages;
static __thread bool recording;

static bool isPosterProcess(void)
{
    const char *name = getprogname();
    return !strcmp(name, "PosterBoard") || !strcmp(name, "PaperBoard");
}

static void recordFormat(os_log_type_t type, const char *format)
{
    if (!format || recording || !isPosterProcess() ||
        __atomic_fetch_add(&messages, 1, __ATOMIC_RELAXED) >= 100) return;
    recording = true;
    char path[180], message[sizeof(((struct mali_log_in *)0)->text)];
    snprintf(path, sizeof(path), "/private/var/tmp/PearlWallpaper-%s-h20.log", getprogname());
    // Keep the format literal as evidence; packed os_log arguments are not
    // printf varargs and must never be interpreted as such.
    snprintf(message, sizeof(message), "PearlWallpaper: %s log[%u] %.130s", getprogname(), type, format);
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW, 0644);
    if (fd >= 0) {
        dprintf(fd, "type=%u format=%s\n", type, format);
        close(fd);
    }
    io_service_t service = IOServiceGetMatchingService(MACH_PORT_NULL, IOServiceMatching(MALI_SERVICE));
    if (service) {
        io_connect_t connection = IO_OBJECT_NULL;
        if (IOServiceOpen(service, mach_task_self(), 0, &connection) == KERN_SUCCESS) {
            struct mali_log_in record = {0};
            strlcpy(record.text, message, sizeof(record.text));
            IOConnectCallStructMethod(connection, MALI_LOG, &record, sizeof(record), NULL, NULL);
            IOServiceClose(connection);
        }
        IOObjectRelease(service);
    }
    recording = false;
}

static void captureLog(void *dso, os_log_t log, os_log_type_t type,
    const char *format, uint8_t *buffer, uint32_t bytes)
{
    recordFormat(type, format);
    _os_log_impl(dso, log, type, format, buffer, bytes);
}
static void captureError(void *dso, os_log_t log, os_log_type_t type,
    const char *format, uint8_t *buffer, uint32_t bytes)
{
    recordFormat(type, format);
    _os_log_error_impl(dso, log, type, format, buffer, bytes);
}
static void captureFault(void *dso, os_log_t log, os_log_type_t type,
    const char *format, uint8_t *buffer, uint32_t bytes)
{
    recordFormat(type, format);
    _os_log_fault_impl(dso, log, type, format, buffer, bytes);
}
#define POSTER_INTERPOSE(replacement, original) \
    __attribute__((used, section("__DATA,__interpose"))) \
    static const struct { const void *newFunction; const void *oldFunction; } \
    interpose_##original = { (const void *)&replacement, (const void *)&original }
POSTER_INTERPOSE(captureLog, _os_log_impl);
POSTER_INTERPOSE(captureError, _os_log_error_impl);
POSTER_INTERPOSE(captureFault, _os_log_fault_impl);

__attribute__((constructor)) static void startDiagnostics(void)
{
    recordFormat(OS_LOG_TYPE_DEFAULT, "poster diagnostics installed h20");
}
