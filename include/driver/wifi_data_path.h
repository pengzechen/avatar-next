/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   driver/wifi_data_path.h — WiFi 数据面与网络栈之间的边界

   WiFi 驱动把 802.11 数据帧解成以太网帧后，通过 RX callback 交给
   网络栈；网络栈把以太网帧交给 transmit，由驱动做 LLC/CCMP/ToDS。
   两边都不 include 对方的私有头文件。

   这层只负责“数据怎么过”，不负责 scan/connect/WPA2；后者属于
   wifi_station 控制面。
*/

#ifndef DRIVER_WIFI_DATA_PATH_H
#define DRIVER_WIFI_DATA_PATH_H

#include "types.h"

/*
   RX：frame 是完整的以太网帧（14 字节头 + payload）。
   返回 0 表示已接收；非 0 丢弃。callback 在 net-poll/NAPI 上下文调用，
   不能睡眠，不能长期持有 frame 指针。
*/
typedef int (*wifi_data_path_rx_cb_t)(void *ctx, const uint8_t *frame, size_t len);

/*
   注册 RX callback；ctx 原样传回。当前在 netif_add 时调用一次。
   如果将来支持运行期重注册，需要在 RX 路径上加同步/RCU。
*/
int wifi_data_path_register_rx(wifi_data_path_rx_cb_t cb, void *ctx);

/* 本机 STA MAC。返回 0 成功。 */
int wifi_data_path_get_mac(uint8_t mac[6]);

/* 是否已关联且 PTK 已安装，可以收发加密数据。 */
int wifi_data_path_is_ready(void);

/* 以太网帧（14 字节头 + payload）交给 WiFi 加密发送。 */
int wifi_data_path_transmit(const uint8_t *frame, size_t len);

/*
   net-poll 每轮调用一次：非阻塞地推进 WiFi RX/NAPI。

   当前只有 polling 后端，没有 PCIe IRQ。未来 IRQ 后端应在 ISR 里
   只 ack + schedule，最终仍从线程/NAPI 调这个函数；它保持为
   “处理一次 RX”的唯一入口，这样 netif/station 不需要知道中断模式。
*/
void wifi_data_path_poll(void);

#endif /* DRIVER_WIFI_DATA_PATH_H */
