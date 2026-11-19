#include <lk/pearl_nv.h>
#include <assert.h>
#include <string.h>
static unsigned char wifi[2048];
static unsigned char bt[440];
static const unsigned char wifi_mac[6]={0x02,0x11,0x22,0x33,0x44,0x55};
static const unsigned char bt_mac[6]={0xe6,0xac,0xb7,0xa9,0xa9,0x30};
static void reset(void)
{
    memset(wifi,0,sizeof(wifi));memset(bt,0,sizeof(bt));
    wifi[0]=7;wifi[2]=10;memcpy(wifi+4,wifi_mac,6);
    wifi[10]='C';wifi[11]='N';
    wifi[257]=3;wifi[259]=1;wifi[260]=8;
    memcpy(bt,bt_mac,6);
}
int main(void)
{
    struct pearl_nv_identity id;
    reset();assert(!pearl_nv_identity_parse(wifi,sizeof(wifi),bt,sizeof(bt),&id));
    assert(id.wifi_valid && id.bt_valid && id.country_valid);
    assert(!memcmp(id.wifi_mac,wifi_mac,6) && !memcmp(id.bt_mac,bt_mac,6));
    assert(id.wifi_bytes==sizeof(wifi) && id.bt_bytes==sizeof(bt));
    assert(id.wifi_tags==1 && id.country[0]=='C' && id.country[1]=='N');

    reset();assert(!pearl_nv_identity_parse(wifi,sizeof(wifi),0,0,&id));
    assert(id.wifi_valid && !id.bt_valid && id.bt_bytes==0);
    reset();assert(!pearl_nv_identity_parse(0,0,bt,sizeof(bt),&id));
    assert(!id.wifi_valid && id.bt_valid && id.wifi_bytes==0);

    reset();bt[0]=1;assert(pearl_nv_identity_parse(0,0,bt,sizeof(bt),&id));
    reset();assert(pearl_nv_identity_parse(0,0,bt,5,&id));

    reset();memset(wifi+4,0,6);
    assert(!pearl_nv_identity_parse(wifi,sizeof(wifi),bt,sizeof(bt),&id));
    assert(!id.wifi_valid && id.bt_valid);
    reset();const unsigned char template[6]={0,8,0x22,0,0,0};
    memcpy(wifi+4,template,6);
    assert(!pearl_nv_identity_parse(wifi,sizeof(wifi),bt,sizeof(bt),&id));
    assert(!id.wifi_valid && id.bt_valid);
    reset();wifi[10]='c';
    assert(!pearl_nv_identity_parse(wifi,sizeof(wifi),bt,sizeof(bt),&id));
    assert(!id.wifi_valid && !id.country_valid && id.bt_valid);

    reset();assert(!pearl_nv_identity_parse(wifi,sizeof(wifi),bt,PEARL_NV_BT_MAX+1,&id));
    assert(id.wifi_valid && !id.bt_valid);
    reset();assert(!pearl_nv_identity_parse(wifi,PEARL_NV_WIFI_MAX+1,bt,sizeof(bt),&id));
    assert(!id.wifi_valid && id.bt_valid);
    assert(pearl_nv_identity_parse(0,0,0,0,&id));
    return 0;
}
