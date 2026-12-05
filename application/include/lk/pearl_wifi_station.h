/* SPDX-License-Identifier: GPL-2.0-only */
#pragma once
#include <lk/wifi_station.h>
#define PEARL_WIFI_WLAN_BMC 4U
#define PEARL_WIFI_WLAN_AP 5U
int pearl_wifi_station_command(const struct lk_wifi_station *,unsigned,unsigned,void *,unsigned,unsigned *);
int pearl_wifi_station_management(const void *,unsigned,unsigned,void *,unsigned,unsigned *);
int pearl_wifi_station_rx(const void *,unsigned,struct lk_wifi_rx_packet *);
int pearl_wifi_station_event(struct lk_wifi_station *,const void *,unsigned,lk_u64);
