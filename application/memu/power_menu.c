/* LK power-menu action: PMIC shutdown.  It does not write a partition or
 * change the Android slot. */
#include <lk/log.h>
#include <lk/memu.h>
#include <lk/pearl_options.h>
#include <lk/pearl_power.h>

struct lk_boot_options lk_boot_options = {.cdc = 1};
int lk_usb_mode = LK_PEARL_USB_DEBUG;

_Noreturn void lk_pearl_power_off(void *context)
{
    (void)context;
    lk_puts("YukinoXNU: PMIC shutdown\n");
    if (lk_device_pmic_shutdown()) {
        lk_puts("YukinoXNU: PMIC shutdown refused; hold power to reset\n");
        for (;;) __asm__ volatile("wfe");
    }
    for (;;) __asm__ volatile("wfe");
}
