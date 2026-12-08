/*
   SPDX-License-Identifier: MIT

   net/wifi_netif.h — WiFi（wlan0）到 lwIP 的桥接接口

   实现放在 net/lwip_port/netif_wifi.c：
   - WIFI=rtl8852be 时接 rtw89 MLME 的 CCMP 数据通路；
   - 其它构建是空桩，net_init() 可以无条件下调用。
*/

#ifndef NET_WIFI_NETIF_H
#define NET_WIFI_NETIF_H

#include "types.h"

/* 关联 + 4-way 完成后，把 wl0 加进 lwIP 并启动 DHCP。返回 0 成功。 */
int wifi_netif_add(void);

/* net_poll_once() 每轮调用：轮询 WiFi RX 环并检查 DHCP 结果。 */
void wifi_netif_poll(void);

/* WiFi RX 解出以太网帧后交给 lwIP。返回 0 成功。 */
int wifi_netif_input(const uint8_t *frame, size_t len);

/* 查询 wl0 的 IPv4 配置（网络字节序的 4 字节）。返回 0 表示已拿到地址。 */
int wifi_netif_get_ip(uint8_t ip[4], uint8_t mask[4], uint8_t gw[4]);

/* 取 wl0 的 lwIP netif 指针；没加入/没编 WiFi 时返回 NULL。 */
struct netif;
struct netif *wifi_netif_get(void);
int wifi_tx_try_reserve(size_t len);

#endif /* NET_WIFI_NETIF_H */
