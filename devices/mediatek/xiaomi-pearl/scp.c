/* SPDX-License-Identifier: MIT */
#include <lk/adt.h>
#include <lk/xnu.h>
#include <lk/pearl_scp.h>

int lk_device_xnu_scp(struct lk_adt_writer *, const struct lk_xnu_environment *);

int lk_device_xnu_scp(struct lk_adt_writer *w, const struct lk_xnu_environment *env)
{
    struct pearl_scp_config c;
    if (!w || !env || !env->tree || !env->memory_map ||
        pearl_scp_config_read(env->tree, &c) || pearl_scp_config_owned(env->memory_map, &c))
        return 0;
    /* A dedicated late driver contract. Generic IOKit drivers do not consume
     * the original Linux SCP reg/interrupt properties during early boot. */
    return lk_adt_begin(w, "yukino-scp") ||
        lk_adt_string(w, "compatible", "xiaomi,pearl-scp-rv55-v2") ||
        lk_adt_property(w, "config", &c, sizeof(c)) || lk_adt_end(w);
}
