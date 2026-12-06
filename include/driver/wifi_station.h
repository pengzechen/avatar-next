/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   driver/wifi_station.h — WiFi station 控制面/统计接口

   当前只导出统计快照；后续 scan/connect/disconnect/config 也放这里。
   station 内部会调用 wifi_data_path 和硬件适配层，不反向依赖 net/lwIP。
*/

#ifndef DRIVER_WIFI_STATION_H
#define DRIVER_WIFI_STATION_H

#include "types.h"

/*
   链路统计快照。只读、无锁：计数器是 u32，允许在采样时轻微跳动；
   不要在 ISR 里做格式化，拷贝到本地后再打印。
*/
struct wifi_station_stats {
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

void wifi_station_get_stats(struct wifi_station_stats *out);

/*
   启动 station：初始化 MLME、扫已知信道并连接。hw 是底层驱动句柄
   （当前是 struct rtw89_dev *）；适配层只调用这个入口，不在这里做连接。
*/
int wifi_station_start(void *hw);

/* 上游 mac80211 RX 回调的入口；解析后由 station 自己释放 skb。 */
void wifi_station_rx_mgmt(const uint8_t *p, unsigned int len);

#endif /* DRIVER_WIFI_STATION_H */
