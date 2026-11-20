#pragma once

/* Per-boot advanced-menu state.  Nothing is written to UFS or PMIC NVM. */
struct lk_boot_options {
    int cdc;             /* XNU USB CDC probe: yukino-usb=1/0 */
};

extern struct lk_boot_options lk_boot_options
    __attribute__((visibility("hidden")));
