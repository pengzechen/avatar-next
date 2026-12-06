/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   stats.c — WiFi station 计数器/链路快照

   计数器由 MLME 各阶段直接递增（都是 uint32_t，单写者/采样允许轻微跳动）；
   对外只通过 wifi_station_get_stats() 拷贝一份，避免跨文件 extern。
*/

#include "station/station_internal.h"
#include "driver/wifi_station.h"
#include "string.h"

uint32_t rtw89_rx_frames;
uint32_t rtw89_mgmt_rx;
uint32_t rtw89_rx_beacons;
uint32_t rtw89_rx_probe_resp;
uint32_t rtw89_auth_ok;
uint32_t rtw89_assoc_ok;
uint32_t rtw89_auth_status = 0xffff;
uint32_t rtw89_assoc_status = 0xffff;
uint32_t rtw89_assoc_aid;
uint32_t rtw89_eapol_rx;
uint32_t rtw89_rx_data_frames;
uint32_t rtw89_rx_to_me;
uint32_t rtw89_rx_protected;
uint32_t rtw89_rx_llc_ok;
uint32_t rtw89_rx_llc_bad;
uint32_t rtw89_rx_to_stack;
uint32_t rtw89_rx_arp;
uint32_t rtw89_tx_eth_ok;
uint32_t rtw89_tx_eth_err;
uint32_t rtw89_tx_eth_enomem;
uint32_t rtw89_tx_eth_enospc;
uint32_t rtw89_tx_eth_eother;
uint32_t rtw89_eapol_msg1;
uint32_t rtw89_eapol_msg2_tx;
uint32_t rtw89_eapol_msg3_rx;
uint32_t rtw89_eapol_msg4_tx;
uint32_t rtw89_eapol_mic_ok;
uint32_t rtw89_eapol_mic_bad;
uint32_t rtw89_wpa_state;
uint32_t rtw89_auth_rx;
uint32_t rtw89_assoc_rx;
uint32_t rtw89_deauth_rx;
uint32_t rtw89_vif_ok;
uint32_t rtw89_vif_rc = 0xffff;
uint32_t rtw89_vif_port_cfg;
uint32_t rtw89_vif_cam_ctrl;
uint32_t rtw89_vif_mac_id = 0xff;
uint32_t rtw89_vif_assoc_rc = 0xffff;
uint8_t rtw89_rx_bssid[6];
uint8_t rtw89_rx_ssid[33];
uint8_t rtw89_mlme_bssid[6];
uint8_t rtw89_mlme_ssid[33];

void wifi_station_get_stats(struct wifi_station_stats *out)
{
    if (!out)
        return;

    memset(out, 0, sizeof(*out));
    out->rx_frames = rtw89_rx_frames;
    out->rx_mgmt = rtw89_mgmt_rx;
    out->rx_beacons = rtw89_rx_beacons;
    out->rx_probe_resp = rtw89_rx_probe_resp;
    out->auth_ok = rtw89_auth_ok;
    out->assoc_ok = rtw89_assoc_ok;
    out->assoc_aid = rtw89_assoc_aid;
    out->auth_status = rtw89_auth_status;
    out->assoc_status = rtw89_assoc_status;
    out->eapol_rx = rtw89_eapol_rx;
    out->eapol_msg1 = rtw89_eapol_msg1;
    out->eapol_msg2_tx = rtw89_eapol_msg2_tx;
    out->eapol_msg3_rx = rtw89_eapol_msg3_rx;
    out->eapol_msg4_tx = rtw89_eapol_msg4_tx;
    out->eapol_mic_ok = rtw89_eapol_mic_ok;
    out->eapol_mic_bad = rtw89_eapol_mic_bad;
    out->wpa_state = rtw89_wpa_state;
    out->rx_data_frames = rtw89_rx_data_frames;
    out->rx_to_me = rtw89_rx_to_me;
    out->rx_protected = rtw89_rx_protected;
    out->rx_llc_ok = rtw89_rx_llc_ok;
    out->rx_llc_bad = rtw89_rx_llc_bad;
    out->rx_to_stack = rtw89_rx_to_stack;
    out->rx_arp = rtw89_rx_arp;
    out->tx_eth_ok = rtw89_tx_eth_ok;
    out->tx_eth_err = rtw89_tx_eth_err;
    out->tx_eth_enomem = rtw89_tx_eth_enomem;
    out->tx_eth_enospc = rtw89_tx_eth_enospc;
    out->tx_eth_eother = rtw89_tx_eth_eother;
    out->auth_rx = rtw89_auth_rx;
    out->assoc_rx = rtw89_assoc_rx;
    out->deauth_rx = rtw89_deauth_rx;
    out->vif_ok = rtw89_vif_ok;
    out->vif_rc = rtw89_vif_rc;
    out->vif_assoc_rc = rtw89_vif_assoc_rc;
    out->vif_mac_id = rtw89_vif_mac_id;
    out->vif_port_cfg = rtw89_vif_port_cfg;
    out->vif_cam_ctrl = rtw89_vif_cam_ctrl;
    memcpy(out->bssid, rtw89_mlme_bssid, sizeof(out->bssid));
    memcpy(out->ssid, rtw89_mlme_ssid, sizeof(out->ssid));
    memcpy(out->rx_bssid, rtw89_rx_bssid, sizeof(out->rx_bssid));
    memcpy(out->rx_ssid, rtw89_rx_ssid, sizeof(out->rx_ssid));
}
