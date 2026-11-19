#pragma once
#include <lk/types.h>

_Noreturn void lk_pearl_power_off(void *context)
    __attribute__((visibility("hidden")));
/* PMIC MT6363 TOP_CFG_ELR5 (0x14b) global shutdown. 0 on success. */
int lk_device_pmic_shutdown(void);
