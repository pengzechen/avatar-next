/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   driver/wifi_link.h — WiFi 数据面与网络栈之间的窄接口

   driver/wifi（硬件/MLME）只依赖这几个函数，不 include lwIP；
   net/lwip_port/netif_wifi.c 只实现 RX callback 并调用 TX/poll。
   这样将来换掉 lwIP、加 AP 模式或第二个 WiFi 网卡时，不需要动
   MLME 的帧处理代码。
*/

#ifndef DRIVER_WIFI_LINK_H
#define DRIVER_WIFI_LINK_H

#include "types.h"

/*
   RX：WiFi 已把 802.11 帧解成以太网帧（DA/SA/type + payload）。
   返回 0 表示已接收；非 0 丢弃。callback 在 net-poll/NAPI 上下文调用，
   不能睡眠，不能长期持有 frame 指针。
*/
typedef int (*wifi_link_rx_cb_t)(void *ctx, const uint8_t *frame, size_t len);

/* 注册/替换 RX callback；ctx 原样传回。 */
int wifi_link_register_rx(wifi_link_rx_cb_t cb, void *ctx);

/* 本机 STA MAC。返回 0 成功。 */
int wifi_link_get_mac(uint8_t mac[6]);

/* 是否已关联且 PTK 已安装，可以收发加密数据。 */
int wifi_link_is_up(void);

/* 以太网帧（14 字节头 + payload）交给 WiFi 加密发送。 */
int wifi_link_send_eth(const uint8_t *frame, size_t len);

/* net-poll 每轮调用一次：非阻塞地推进 WiFi RX/NAPI。 */
void wifi_link_poll(void);

#endif /* DRIVER_WIFI_LINK_H */
