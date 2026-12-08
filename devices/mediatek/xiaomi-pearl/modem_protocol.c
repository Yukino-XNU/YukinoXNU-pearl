/* SPDX-License-Identifier: MIT
 *
 * Parse MT6895 modem reserved-memory, CCIF, DPMAIF, and mddriver metadata
 * from the live bootloader FDT passed to LK.
 */
#include <lk/pearl_modem.h>
#include <lk/memory.h>

static int equal(const char *a, const char *b)
{
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}

static lk_u32 be32(const unsigned char *p)
{
    return ((lk_u32)p[0] << 24) | ((lk_u32)p[1] << 16) |
           ((lk_u32)p[2] << 8) | (lk_u32)p[3];
}

static lk_u64 be64(const unsigned char *p)
{
    return ((lk_u64)be32(p) << 32) | (lk_u64)be32(p + 4);
}

static int text(const struct lk_fdt_event *e, const char *s)
{
    unsigned n = 0;
    while (s[n] && n < e->size && e->value[n] == (unsigned char)s[n]) ++n;
    return !s[n] && n + 1 == e->size && !e->value[n];
}

enum {
    KIND_NONE = 0,
    KIND_TAG,
    KIND_NC_SMEM,
    KIND_C_SMEM,
    KIND_MD_MEM,
    KIND_CCIF,
    KIND_DPMAIF,
    KIND_MDDRIVER,
};

struct modem_node {
    unsigned kind;
    unsigned enabled;
    unsigned reserved;
    unsigned no_map;
    const unsigned char *reg;
    unsigned reg_bytes;
    const unsigned char *modem_info;
    unsigned modem_info_bytes;
    lk_u32 sram_size;
    lk_u32 dpmaif_ver;
    lk_u32 dpmaif_cap;
    lk_u32 md_gen;
    lk_u32 ap_plat;
    lk_u32 pwr_flow;
    lk_u32 epon_off;
    lk_u32 ccb_gear;
};

struct modem_scan {
    struct modem_node node[3];
    struct pearl_modem_config cfg;
    unsigned seen_tag, seen_nc, seen_c, seen_ccif, seen_dpmaif, seen_md;
};

static int visit_modem(const struct lk_fdt_event *e, void *cookie)
{
    struct modem_scan *s = (struct modem_scan *)cookie;
    if (e->depth > 2) return 0;
    struct modem_node *n = &s->node[e->depth];

    if (e->type == LK_FDT_NODE_BEGIN) {
        memset(n, 0, sizeof(*n));
        n->enabled = 1;
        n->reserved = (e->depth == 1 && equal(e->name, "reserved-memory"));
    } else if (e->type == LK_FDT_PROPERTY) {
        if (e->depth != 2) return 0;
        if (equal(e->name, "compatible")) {
            if (s->node[1].reserved) {
                if (text(e, "mediatek,ccci_tag_mem")) n->kind = KIND_TAG;
                else if (text(e, "mediatek,ap_md_nc_smem")) n->kind = KIND_NC_SMEM;
                else if (text(e, "mediatek,ap_md_c_smem")) n->kind = KIND_C_SMEM;
                else if (text(e, "mediatek,md_mem_usage")) n->kind = KIND_MD_MEM;
            } else {
                if (text(e, "mediatek,ccci_ccif")) n->kind = KIND_CCIF;
                else if (text(e, "mediatek,dpmaif")) n->kind = KIND_DPMAIF;
                else if (text(e, "mediatek,mddriver")) n->kind = KIND_MDDRIVER;
            }
        } else if (equal(e->name, "status")) {
            /* Recovery FDT marks mddriver disabled without a NUL terminator
             * (raw 8 bytes "disabled"); accept only explicit "okay"/"ok". */
            n->enabled = text(e, "okay") || text(e, "ok");
        } else if (equal(e->name, "reg")) {
            n->reg = e->value;
            n->reg_bytes = e->size;
        } else if (equal(e->name, "no-map")) {
            n->no_map = (e->size == 0);
        } else if (equal(e->name, "mediatek,sram_size") && e->size == 4) {
            n->sram_size = be32(e->value);
        } else if (equal(e->name, "mediatek,dpmaif_ver") && e->size == 4) {
            n->dpmaif_ver = be32(e->value);
        } else if (equal(e->name, "mediatek,dpmaif_cap") && e->size == 4) {
            n->dpmaif_cap = be32(e->value);
        } else if (equal(e->name, "mediatek,md_generation") && e->size == 4) {
            n->md_gen = be32(e->value);
        } else if (equal(e->name, "mediatek,ap_plat_info") && e->size == 4) {
            n->ap_plat = be32(e->value);
        } else if (equal(e->name, "mediatek,power_flow_config") && e->size == 4) {
            n->pwr_flow = be32(e->value);
        } else if (equal(e->name, "mediatek,offset_epon_md1") && e->size >= 4) {
            n->epon_off = be32(e->value);
        } else if (equal(e->name, "md1_ccb_cap_gear") && e->size == 4) {
            n->ccb_gear = be32(e->value);
        } else if (equal(e->name, "ccci,modem_info_v2") && e->size > 0 &&
                   e->size <= PEARL_MODEM_INFO_MAX) {
            n->modem_info = e->value;
            n->modem_info_bytes = e->size;
        }
    } else if (e->type == LK_FDT_NODE_END && e->depth == 2) {
        switch (n->kind) {
        case KIND_TAG:
            if (n->enabled && n->reg && n->reg_bytes == 16) {
                s->cfg.tag.base = be64(n->reg);
                s->cfg.tag.size = be64(n->reg + 8);
                s->seen_tag = 1;
            }
            break;
        case KIND_NC_SMEM:
            if (n->enabled && n->reg && n->reg_bytes == 16) {
                s->cfg.nc_smem.base = be64(n->reg);
                s->cfg.nc_smem.size = be64(n->reg + 8);
                s->seen_nc = 1;
            }
            break;
        case KIND_C_SMEM:
            if (n->enabled && n->reg && n->reg_bytes == 16) {
                s->cfg.c_smem.base = be64(n->reg);
                s->cfg.c_smem.size = be64(n->reg + 8);
                s->seen_c = 1;
            }
            break;
        case KIND_MD_MEM:
            if (n->enabled && n->reg && n->reg_bytes == 16 &&
                s->cfg.md_mem_count < PEARL_MODEM_MAX_MD_MEM) {
                struct pearl_modem_range r = { be64(n->reg), be64(n->reg + 8) };
                /* Insert sorted by base ascending so md_mem[0] is bank0 (0xd0000000). */
                unsigned pos = s->cfg.md_mem_count;
                while (pos > 0 && s->cfg.md_mem[pos - 1].base > r.base) {
                    s->cfg.md_mem[pos] = s->cfg.md_mem[pos - 1];
                    --pos;
                }
                s->cfg.md_mem[pos] = r;
                s->cfg.md_mem_count++;
            }
            break;
        case KIND_CCIF:
            if (n->enabled && n->reg && n->reg_bytes >= 32) {
                s->cfg.ccif_ap_base = be64(n->reg);
                s->cfg.ccif_md_base = be64(n->reg + 16);
                s->cfg.ccif_sram_size = n->sram_size ? n->sram_size : 0x200U;
                s->seen_ccif = 1;
            }
            break;
        case KIND_DPMAIF:
            if (n->enabled && n->reg && n->reg_bytes >= 64) {
                s->cfg.dpmaif_ao_base      = be64(n->reg);
                s->cfg.dpmaif_pd_base      = be64(n->reg + 16);
                s->cfg.dpmaif_md_misc_base = be64(n->reg + 32);
                s->cfg.dpmaif_sram_base    = be64(n->reg + 48);
                s->cfg.dpmaif_ver          = n->dpmaif_ver;
                s->cfg.dpmaif_cap          = n->dpmaif_cap;
                s->seen_dpmaif = 1;
            }
            break;
        case KIND_MDDRIVER:
            if (n->reg && n->reg_bytes >= 16) {
                s->cfg.l2sram_base = be64(n->reg);
                s->cfg.l2sram_size = (lk_u32)be64(n->reg + 8);
            }
            s->cfg.md_generation     = n->md_gen;
            s->cfg.ap_plat_info      = n->ap_plat;
            s->cfg.power_flow_config = n->pwr_flow;
            s->cfg.epon_offset       = n->epon_off;
            s->cfg.ccb_cap_gear      = n->ccb_gear;
            s->cfg.md_enabled        = n->enabled ? 1U : 0U;
            if (n->modem_info && n->modem_info_bytes <= PEARL_MODEM_INFO_MAX) {
                memcpy(s->cfg.modem_info, n->modem_info, n->modem_info_bytes);
                s->cfg.modem_info_bytes = n->modem_info_bytes;
            }
            s->seen_md = 1;
            break;
        default:
            break;
        }
    }
    return 0;
}

int pearl_modem_config_read(const struct lk_fdt *tree, struct pearl_modem_config *out)
{
    if (!tree || !out) return -1;
    struct modem_scan s;
    memset(&s, 0, sizeof(s));
    if (lk_fdt_visit(tree, visit_modem, &s)) return -1;
    if (!s.seen_tag || !s.seen_nc || !s.seen_c || !s.cfg.md_mem_count ||
        !s.seen_ccif || !s.seen_dpmaif || !s.seen_md)
        return -1;
    if (!s.cfg.tag.size || s.cfg.tag.size > 0x100000ULL ||
        !s.cfg.nc_smem.size || !s.cfg.c_smem.size)
        return -1;
    *out = s.cfg;
    return 0;
}

static int range_is_reserved(const struct lk_memory_map *map, const struct pearl_modem_range *r)
{
    if (!r->size || r->size > ~(lk_u64)0 - r->base) return 0;
    struct lk_memory_range target = { r->base, r->size };
    for (lk_u32 i = 0; i < map->reserved_count; ++i) {
        if (lk_memory_range_contains(&map->reserved[i], &target))
            return 1;
    }
    return 0;
}

int pearl_modem_config_owned(const struct lk_memory_map *map, const struct pearl_modem_config *cfg)
{
    if (!map || !cfg) return -1;
    if (!range_is_reserved(map, &cfg->tag) ||
        !range_is_reserved(map, &cfg->nc_smem) ||
        !range_is_reserved(map, &cfg->c_smem))
        return -1;
    if (!cfg->md_mem_count || cfg->md_mem_count > PEARL_MODEM_MAX_MD_MEM)
        return -1;
    for (lk_u32 i = 0; i < cfg->md_mem_count; ++i) {
        if (!range_is_reserved(map, &cfg->md_mem[i]))
            return -1;
    }
    return 0;
}
