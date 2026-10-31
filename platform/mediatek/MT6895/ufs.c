#include <lk/xnu_storage.h>

/* pearl's UFS takeover is not implemented yet: the MT6895 host needs the
 * REFCLK -> SiP device reset -> HCE -> AHIT -> DME_SET -> LINK_STARTUP
 * sequence (see the pearl bring-up shim's mtkufs.c) before any queue can be
 * used. Until that lands and is verified on hardware, every hook reports the
 * controller as inadmissible so the native adapter runs without a root device
 * instead of driving registers we have not validated.
 */

int lk_xnu_platform_ufs(const char *name, lk_u64 base, lk_u64 size,
                        const struct lk_dma_io *io, lk_u32 *flags)
{
    (void)name; (void)base; (void)size; (void)io;
    if (flags) *flags = 0;
    return -1;
}

int lk_xnu_platform_ufs_resource(const char *name, lk_u64 base, lk_u64 size)
{
    (void)name; (void)base; (void)size;
    return -1;
}

int lk_xnu_platform_ufs_prepare(const struct lk_dma_io *io, lk_u64 (*map)(lk_u64, lk_u64),
                                struct lk_ufs_link_state *state, int recover)
{
    (void)io; (void)map; (void)state; (void)recover;
    return -1;
}

int lk_xnu_platform_ufs_power(const struct lk_dma_io *io,
                              struct lk_ufs_power_state *state, unsigned level)
{
    (void)io; (void)state; (void)level;
    return -1;
}
