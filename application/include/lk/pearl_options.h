#pragma once

/* Per-boot advanced-menu state.  Nothing is written to UFS or PMIC NVM. */
struct lk_boot_options {
    int cdc;             /* XNU USB CDC probe: yukino-usb=1/0 */
};

extern struct lk_boot_options lk_boot_options
    __attribute__((visibility("hidden")));

/* Per-boot USB mode: 0=off, 1=CDC, 2=Apple gadget. */
extern int lk_usb_mode
    __attribute__((visibility("hidden")));
