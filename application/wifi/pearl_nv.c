/* SPDX-License-Identifier: MIT */
#include <lk/pearl_nv.h>
#include <lk/wifi_nvram.h>
static int country_char(unsigned char c)
{
    return (c>='A'&&c<='Z') || c=='0';
}
int pearl_nv_identity_parse(const void *wifi,unsigned wifi_bytes,
                            const void *bt,unsigned bt_bytes,
                            struct pearl_nv_identity *out)
{
    if(!out)return -1;
    *out=(struct pearl_nv_identity){.wifi_bytes=wifi_bytes,.bt_bytes=bt_bytes};
    int any=0;
    if(wifi && wifi_bytes && wifi_bytes<=PEARL_NV_WIFI_MAX){
        struct lk_wifi_nvram n;
        if(!lk_wifi_nvram_open(wifi,wifi_bytes,&n)){
            for(unsigned i=0;i<6;++i)out->wifi_mac[i]=n.mac[i];
            out->country[0]=n.country[0];out->country[1]=n.country[1];
            out->wifi_valid=1;out->wifi_tags=n.tags;
            out->country_valid=country_char(n.country[0])&&country_char(n.country[1]);
            any=1;
        }
    }
    if(bt && bt_bytes>=6 && bt_bytes<=PEARL_NV_BT_MAX){
        const unsigned char *p=bt;unsigned value=0;
        for(unsigned i=0;i<6;++i){out->bt_mac[i]=p[i];value|=p[i];}
        if(value && !(out->bt_mac[0]&1)){out->bt_valid=1;any=1;}
    }
    return any?0:-1;
}
