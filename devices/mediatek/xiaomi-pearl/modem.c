/* SPDX-License-Identifier: MIT */
#include <lk/adt.h>
#include <lk/xnu.h>
#include <lk/pearl_modem.h>

int lk_device_xnu_modem(struct lk_adt_writer *, const struct lk_xnu_environment *);

int lk_device_xnu_modem(struct lk_adt_writer *w, const struct lk_xnu_environment *env)
{
    struct pearl_modem_config cfg;
    if (!w || !env || !env->tree || !env->memory_map ||
        pearl_modem_config_read(env->tree, &cfg) ||
        pearl_modem_config_owned(env->memory_map, &cfg))
        return 0;
    /* Dedicated late driver node; generic early IOKit drivers do not touch
     * the live Linux mddriver/ccif/dpmaif registers during early boot. */
    return lk_adt_begin(w, "yukino-modem") ||
        lk_adt_string(w, "compatible", "xiaomi,pearl-mt6895-modem-v1") ||
        lk_adt_property(w, "config", &cfg, sizeof(cfg)) ||
        lk_adt_end(w);
}
