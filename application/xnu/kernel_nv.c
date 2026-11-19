/* SPDX-License-Identifier: MIT */
/* Boot-time read-only extraction of the factory identity from nvdata.
 * The partition is ext4, but XNU only needs two immutable files. Reuse the
 * bounded GPT/ext4 readers instead of mounting an untrusted user filesystem. */
#include <libkern/libkern.h>
#include <lk/ext4.h>
#include <lk/pearl_nv.h>
#include <lk/xnu_storage.h>
#define NV_WIFI_PATH "/APCFG/APRDEB/WIFI"
#define NV_BT_PATH "/APCFG/APRDEB/BT_Addr"
static unsigned char wifi_blob[PEARL_NV_WIFI_MAX];
static unsigned char bt_blob[PEARL_NV_BT_MAX];
static struct pearl_nv_identity identity;
static unsigned wifi_used,bt_used;
static int state;
int pearl_nv_probe(void)
{
    if(state)return state;
    state=-1;
    struct lk_native_partition part;
    int e=yukino_storage_partition_open("nvdata",&part);
    unsigned fallback=0;
    if(e){
        /* Android maps nvdata to sdc13, GPT entry index 12 (zero-based).
         * Use it only when the label lookup fails and the 64 MiB size still
         * matches; the ext4 parser then validates the actual contents. */
        e=yukino_storage_partition_open_index(12,&part);
        fallback=1;
        if(!e && part.bytes!=67108864ULL)e=LK_BLOCK_INVALID;
    }
    if(e){
        printf("YukinoXNU: NV nvdata partition unavailable=%d\n",e);
        return state;
    }
    printf("YukinoXNU: NV nvdata gpt=%s bytes=%llu\n",
        fallback?"index12":"name",(unsigned long long)part.bytes);
    struct lk_ext4 fs;
    struct lk_ext4_io io={&part,part.bytes,yukino_storage_partition_read};
    e=lk_ext4_open(&fs,&io);
    if(e){
        printf("YukinoXNU: NV nvdata ext4 open failed=%d\n",e);
        return state;
    }
    unsigned used=0;
    int we=lk_ext4_file(&fs,NV_WIFI_PATH,wifi_blob,sizeof(wifi_blob),&used);
    if(!we)wifi_used=used;
    used=0;
    int be=lk_ext4_file(&fs,NV_BT_PATH,bt_blob,sizeof(bt_blob),&used);
    if(!be)bt_used=used;
    int pe=pearl_nv_identity_parse(we?0:wifi_blob,wifi_used,
                                   be?0:bt_blob,bt_used,&identity);
    printf("YukinoXNU: NV nvdata ext4=%d wifi=%d/%u bt=%d/%u id=%u/%u/%u tags=%u rc=%d\n",
        e,we,wifi_used,be,bt_used,identity.wifi_valid,identity.bt_valid,
        identity.country_valid,identity.wifi_tags,pe);
    if(!pe)state=1;
    /* Publishing is deferred to the WiFi service start, where IOKit registry
     * access is already safe. The bsd_init path only extracts and validates. */
    return state;
}
const struct pearl_nv_identity *pearl_nv_identity(void)
{return state==1?&identity:0;}
const void *pearl_nv_wifi_blob(unsigned *bytes)
{
    if(bytes)*bytes=state==1?wifi_used:0;
    return state==1&&wifi_used?wifi_blob:0;
}
const void *pearl_nv_bt_blob(unsigned *bytes)
{
    if(bytes)*bytes=state==1?bt_used:0;
    return state==1&&bt_used?bt_blob:0;
}
