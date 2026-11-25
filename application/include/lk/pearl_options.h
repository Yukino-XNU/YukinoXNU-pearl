#pragma once

/* Per-boot advanced-menu state.  Nothing is written to UFS or PMIC NVM. */
struct lk_boot_options {
    int cdc;             /* XNU USB CDC probe: yukino-usb=1/0 */
};

extern struct lk_boot_options lk_boot_options
    __attribute__((visibility("hidden")));

/* The advanced menu switches between Apple USB and the composite debug USB. */
enum lk_pearl_usb_mode {
    LK_PEARL_USB_APPLE = 2,
    LK_PEARL_USB_DEBUG = 3,
};
extern int lk_usb_mode
    __attribute__((visibility("hidden")));
