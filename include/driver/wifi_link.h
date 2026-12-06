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

/*
   注册 RX callback；ctx 原样传回。当前在 netif_add 时调用一次。
   如果将来支持运行期重注册，需要在 RX 路径上加同步/RCU。
*/
int wifi_link_register_rx(wifi_link_rx_cb_t cb, void *ctx);

/* 本机 STA MAC。返回 0 成功。 */
int wifi_link_get_mac(uint8_t mac[6]);

/* 是否已关联且 PTK 已安装，可以收发加密数据。 */
int wifi_link_is_up(void);

/* 以太网帧（14 字节头 + payload）交给 WiFi 加密发送。 */
int wifi_link_send_eth(const uint8_t *frame, size_t len);

/*
   net-poll 每轮调用一次：非阻塞地推进 WiFi RX/NAPI。

   当前只有 polling 后端，没有 PCIe IRQ。未来 IRQ 后端应在 ISR 里
   只 ack + schedule，最终仍从线程/NAPI 调这个函数；它保持为
   “处理一次 RX”的唯一入口，这样 netif/core 不需要知道中断模式。
*/
void wifi_link_poll(void);

/*
   链路统计快照。只读、无锁：计数器是 u32，允许在采样时轻微跳动；
   不要在 ISR 里做格式化，拷贝到本地后再打印。
*/
struct wifi_link_stats {
    uint32_t rx_frames;
    uint32_t rx_mgmt;
    uint32_t rx_beacons;
    uint32_t rx_probe_resp;
    uint32_t auth_ok;
    uint32_t assoc_ok;
    uint32_t assoc_aid;
    uint32_t auth_status;
    uint32_t assoc_status;
    uint32_t eapol_rx;
    uint32_t eapol_msg1;
    uint32_t eapol_msg2_tx;
    uint32_t eapol_msg3_rx;
    uint32_t eapol_msg4_tx;
    uint32_t eapol_mic_ok;
    uint32_t eapol_mic_bad;
    uint32_t wpa_state;
    uint32_t rx_data_frames;
    uint32_t rx_to_me;
    uint32_t rx_protected;
    uint32_t rx_llc_ok;
    uint32_t rx_llc_bad;
    uint32_t rx_to_stack;
    uint32_t rx_arp;
    uint32_t tx_eth_ok;
    uint32_t tx_eth_err;
    uint32_t tx_eth_enomem;
    uint32_t tx_eth_enospc;
    uint32_t tx_eth_eother;
    uint32_t auth_rx;
    uint32_t assoc_rx;
    uint32_t deauth_rx;
    uint32_t vif_ok;
    uint32_t vif_rc;
    uint32_t vif_assoc_rc;
    uint32_t vif_mac_id;
    uint32_t vif_port_cfg;
    uint32_t vif_cam_ctrl;
    uint8_t bssid[6];
    uint8_t ssid[33];
    uint8_t rx_bssid[6];
    uint8_t rx_ssid[33];
};

void wifi_link_get_stats(struct wifi_link_stats *out);

#endif /* DRIVER_WIFI_LINK_H */
