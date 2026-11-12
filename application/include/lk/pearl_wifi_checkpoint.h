/* SPDX-License-Identifier: MIT */
#pragma once
/* Worker context only; no VFS, bus or device lock may be held by caller.
 * Flushes the existing raw console log and reports media errors. */
int pearl_usb_log_checkpoint(void);
/* Explicitly enqueue a bounded diagnostic line before the checkpoint.
 * Does not depend on the normal console routing/drain path. */
int pearl_usb_log_checkpoint_line(const char *);
