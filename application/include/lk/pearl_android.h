#pragma once
#include <lk/types.h>

/* Copy the embedded raw Android Image over LK and enter it at 0x40000000.
 * context is the live FDT pointer supplied by the bootloader.  The boot image
 * must carry the stock Android boot ramdisk so the bootloader assembles the
 * same initrd (boot ramdisk + vendor ramdisk) it uses for Android.  Never
 * returns: failures stay on screen instead of falling back into the menu. */
_Noreturn void lk_pearl_android_enter(void *context)
    __attribute__((visibility("hidden")));
