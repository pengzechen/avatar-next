/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   stats.c — WiFi station 的计数器与链路快照

   计数器由 MLME 各阶段直接递增（都是 uint32_t；单写者，采样时允许轻微
   跳动）。所有状态收在 g_mlme_stats / g_mlme_target 两个对象里，对外只
   通过 wifi_station_get_stats() 拷贝一份，避免跨文件散落几十个 extern。
*/

#include "station/station_internal.h"
#include "driver/wifi_station.h"
#include "string.h"

/*
   几个字段带“还没采样”的哨兵值：auth/assoc 在第一次响应前是 0xffff，
   vif 未建立时 rc 是 0xffff、mac_id 是 0xff。/proc/wifi 依赖这些值区分
   “没走到”和“走失败”，别改成 0。
*/
struct mlme_stats g_mlme_stats = {
    .auth_status = 0xffff,
    .assoc_status = 0xffff,
    .vif_rc = 0xffff,
    .vif_mac_id = 0xff,
    .vif_assoc_rc = 0xffff,
};

struct mlme_target g_mlme_target;

void wifi_station_get_stats(struct wifi_station_stats *out)
{
    if (!out)
        return;

    memset(out, 0, sizeof(*out));
    out->rx_frames = g_mlme_stats.rx_frames;
    out->rx_mgmt = g_mlme_stats.rx_mgmt;
    out->rx_beacons = g_mlme_stats.rx_beacons;
    out->rx_probe_resp = g_mlme_stats.rx_probe_resp;
    out->auth_ok = g_mlme_stats.auth_ok;
    out->assoc_ok = g_mlme_stats.assoc_ok;
    out->assoc_aid = g_mlme_stats.assoc_aid;
    out->auth_status = g_mlme_stats.auth_status;
    out->assoc_status = g_mlme_stats.assoc_status;
    out->eapol_rx = g_mlme_stats.eapol_rx;
    out->eapol_msg1 = g_mlme_stats.eapol_msg1;
    out->eapol_msg2_tx = g_mlme_stats.eapol_msg2_tx;
    out->eapol_msg3_rx = g_mlme_stats.eapol_msg3_rx;
    out->eapol_msg4_tx = g_mlme_stats.eapol_msg4_tx;
    out->eapol_mic_ok = g_mlme_stats.eapol_mic_ok;
    out->eapol_mic_bad = g_mlme_stats.eapol_mic_bad;
    out->wpa_state = g_mlme_stats.wpa_state;
    out->rx_data_frames = g_mlme_stats.rx_data_frames;
    out->rx_to_me = g_mlme_stats.rx_to_me;
    out->rx_protected = g_mlme_stats.rx_protected;
    out->rx_llc_ok = g_mlme_stats.rx_llc_ok;
    out->rx_llc_bad = g_mlme_stats.rx_llc_bad;
    out->rx_to_stack = g_mlme_stats.rx_to_stack;
    out->rx_arp = g_mlme_stats.rx_arp;
    out->tx_eth_ok = g_mlme_stats.tx_eth_ok;
    out->tx_eth_err = g_mlme_stats.tx_eth_err;
    out->tx_eth_enomem = g_mlme_stats.tx_eth_enomem;
    out->tx_eth_enospc = g_mlme_stats.tx_eth_enospc;
    out->tx_eth_eother = g_mlme_stats.tx_eth_eother;
    out->auth_rx = g_mlme_stats.auth_rx;
    out->assoc_rx = g_mlme_stats.assoc_rx;
    out->deauth_rx = g_mlme_stats.deauth_rx;
    out->vif_ok = g_mlme_stats.vif_ok;
    out->vif_rc = g_mlme_stats.vif_rc;
    out->vif_assoc_rc = g_mlme_stats.vif_assoc_rc;
    out->vif_mac_id = g_mlme_stats.vif_mac_id;
    out->vif_port_cfg = g_mlme_stats.vif_port_cfg;
    out->vif_cam_ctrl = g_mlme_stats.vif_cam_ctrl;
    memcpy(out->bssid, g_mlme_target.bssid, sizeof(out->bssid));
    memcpy(out->ssid, g_mlme_target.ssid, sizeof(out->ssid));
    memcpy(out->rx_bssid, g_mlme_stats.rx_bssid, sizeof(out->rx_bssid));
    memcpy(out->rx_ssid, g_mlme_stats.rx_ssid, sizeof(out->rx_ssid));
}
