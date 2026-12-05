#pragma once
/* Pearl adapter for the interface xaga's GPU driver expects from
 * <sys/hakios.pmif.h>.  Pearl already owns a serialized PMIF channel inside
 * the kernel (used by the Wi-Fi power path), so the shim only forwards. */
#include <lk/xnu_pmif.h>

typedef int pmif_status_t;

#define PMIF_OK          0
#define PMIF_BASE        0u
#define PMIF_SID_MT6363  4u
#define PMIF_SID_MT6368  5u

static inline pmif_status_t pmif_init(void)
{
    return PMIF_OK;
}

static inline pmif_status_t pmif_read8(unsigned char sid, unsigned short address,
                                       unsigned char *value)
{
    return yukino_pmif_read(sid, address, value);
}

static inline pmif_status_t pmif_write8(unsigned char sid, unsigned short address,
                                        unsigned char value)
{
    return yukino_pmif_update(sid, address, 0xFFu, value);
}

static inline const char *pmif_status_name(pmif_status_t status)
{
    return status == PMIF_OK ? "ok" : "fail";
}
