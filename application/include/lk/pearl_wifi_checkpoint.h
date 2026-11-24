/* SPDX-License-Identifier: MIT */
#pragma once
/* Worker context only; no VFS, bus or device lock may be held by caller.
 * Flushes the existing raw console log and reports media errors. */
int pearl_usb_log_checkpoint(void);
/* Enqueue a bounded diagnostic line only. Invalid lines are ignored; raw
 * storage is flushed separately by the periodic logger. No drain or wait. */
int pearl_usb_log_checkpoint_line(const char *);
/* Bounded CDC-only diagnostics. No console drain, OS log, VFS, lock or wait. */
int pearl_wifi_log(const char *,...) __attribute__((format(printf,1,2)));
/* Independent RAM breadcrumb: high word is the operation, low word is its
 * register/poll. Single atomic publication, no I/O, allocation or waiting. */
enum pearl_wifi_progress {
    PEARL_WIFI_POLL_BEGIN=1, PEARL_WIFI_PET_END,
    PEARL_WIFI_TRACE_BEGIN, PEARL_WIFI_TRACE_END,
    PEARL_WIFI_READY_BEGIN, PEARL_WIFI_READY_END,
    PEARL_WIFI_READ_BEGIN, PEARL_WIFI_READ_END,
    PEARL_WIFI_WRITE_BEGIN, PEARL_WIFI_WRITE_END,
    PEARL_WIFI_POLL_END, PEARL_WIFI_SLEEP_BEGIN, PEARL_WIFI_SLEEP_END
};
void pearl_wifi_progress_mark(unsigned,unsigned);
unsigned long long pearl_wifi_progress_get(void);
