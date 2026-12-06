/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   station_internal.h — WiFi station 内部共享状态

   只在 driver/wifi/station/ 内使用；对外只暴露 wifi_station.h 的
   API（统计快照，后续 scan/connect）。不要从 net/ 或 probe 直接
   include 这个头。
*/

#ifndef DRIVER_WIFI_STATION_INTERNAL_H
#define DRIVER_WIFI_STATION_INTERNAL_H

#include "types.h"

/* 计数器/状态；定义在 stats.c，snapshot 由 wifi_station_get_stats() 提供。 */
extern uint32_t rtw89_rx_frames;
extern uint32_t rtw89_mgmt_rx;
extern uint32_t rtw89_rx_beacons;
extern uint32_t rtw89_rx_probe_resp;
extern uint32_t rtw89_auth_ok;
extern uint32_t rtw89_assoc_ok;
extern uint32_t rtw89_auth_status;
extern uint32_t rtw89_assoc_status;
extern uint32_t rtw89_assoc_aid;
extern uint32_t rtw89_eapol_rx;
extern uint32_t rtw89_rx_data_frames;
extern uint32_t rtw89_rx_to_me;
extern uint32_t rtw89_rx_protected;
extern uint32_t rtw89_rx_llc_ok;
extern uint32_t rtw89_rx_llc_bad;
extern uint32_t rtw89_rx_to_stack;
extern uint32_t rtw89_rx_arp;
extern uint32_t rtw89_tx_eth_ok;
extern uint32_t rtw89_tx_eth_err;
extern uint32_t rtw89_tx_eth_enomem;
extern uint32_t rtw89_tx_eth_enospc;
extern uint32_t rtw89_tx_eth_eother;
extern uint32_t rtw89_eapol_msg1;
extern uint32_t rtw89_eapol_msg2_tx;
extern uint32_t rtw89_eapol_msg3_rx;
extern uint32_t rtw89_eapol_msg4_tx;
extern uint32_t rtw89_eapol_mic_ok;
extern uint32_t rtw89_eapol_mic_bad;
extern uint32_t rtw89_wpa_state;
extern uint32_t rtw89_auth_rx;
extern uint32_t rtw89_assoc_rx;
extern uint32_t rtw89_deauth_rx;
extern uint32_t rtw89_vif_ok;
extern uint32_t rtw89_vif_rc;
extern uint32_t rtw89_vif_port_cfg;
extern uint32_t rtw89_vif_cam_ctrl;
extern uint32_t rtw89_vif_mac_id;
extern uint32_t rtw89_vif_assoc_rc;
extern uint8_t rtw89_rx_bssid[6];
extern uint8_t rtw89_rx_ssid[33];
extern uint8_t rtw89_mlme_bssid[6];
extern uint8_t rtw89_mlme_ssid[33];

#endif /* DRIVER_WIFI_STATION_INTERNAL_H */
