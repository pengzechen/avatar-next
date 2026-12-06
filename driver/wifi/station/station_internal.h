/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   station_internal.h — WiFi station 私有状态/跨文件声明

   只在 driver/wifi/station/ 内使用；对外只暴露 driver/wifi_station.h
   和 driver/wifi_data_path.h。
*/

#ifndef DRIVER_WIFI_STATION_INTERNAL_H
#define DRIVER_WIFI_STATION_INTERNAL_H

#include "types.h"
#include "rtw89_os.h"
#include "core.h"
#include "reg.h"
#include "chan.h"
#include "pci.h"
#include "mac.h"
#include "fw.h"
#include "cam.h"
#include "security/wpa.h"
#include "driver/wifi_data_path.h"
#include "driver/wifi_station.h"

#define MLME_MAX_AP   16
#define MLME_RSN_MAX  96
#define MLME_EAPOL_MAX 512

struct mlme_ap {
    uint8_t bssid[6];
    uint8_t ssid[33];
    uint8_t ssid_len;
    uint8_t ch;
    uint8_t band;
    uint16_t capab;
    uint16_t bcn_int;
    uint8_t dtim;
    uint8_t rsn[MLME_RSN_MAX];
    uint8_t rsn_len;
    bool valid;
};

struct mlme_wpa {
    uint8_t pmk[32];
    uint8_t ptk[64];
    uint8_t anonce[32];
    uint8_t snonce[32];
    uint8_t gtk[32];
    uint8_t gtk_len;
    uint8_t gtk_keyidx;
    uint8_t state;           /* 0 idle, 1 msg1, 2 msg2 sent, 3 msg3, 4 msg4 sent */
    uint8_t ptk_keyidx;      /* addr CAM 里的单播 key 槽（0/1） */
    uint8_t ptk_sec_cam_idx; /* 真正写进硬件 sec CAM 的索引（TX 描述符用） */
    bool pmk_ready;
    bool ptk_installed;
    bool gtk_installed;
    uint64_t replay;
    uint64_t tx_pn;
};

/* controller/scan state */
extern struct rtw89_dev *g_mlme_dev;
extern wifi_data_path_rx_cb_t g_link_rx_cb;
extern void *g_link_rx_ctx;
extern struct mlme_ap g_aps[MLME_MAX_AP];
extern int g_ap_count;
extern uint16_t g_seq;
extern uint8_t g_ch;
extern struct ieee80211_channel g_chan;
extern struct cfg80211_chan_def g_chandef;

/* vif/assoc state */
extern struct ieee80211_vif *g_vif;
extern struct rtw89_vif *g_rtwvif;

/* WPA state */
extern struct mlme_wpa g_wpa;
extern uint8_t g_ap_rsn[MLME_RSN_MAX];
extern uint8_t g_ap_rsn_len;

extern char rtw89_wpa_ssid[33];
extern char rtw89_wpa_psk[64];

int wifi_station_config_load(void);

/* counters (stats.c) */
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

/* station.c */
uint16_t mlme_be16(const uint8_t *p);
uint64_t mlme_be64(const uint8_t *p);
void mlme_put_be16(uint8_t *p, uint16_t v);
void mlme_put_be64(uint8_t *p, uint64_t v);
void rtw89_mlme_init(struct rtw89_dev *rtwdev);
void mlme_poll(int ms);
void wifi_station_rx_mgmt(const uint8_t *p, unsigned int len);
int mlme_tx(const uint8_t *buf, size_t len);
int rtw89_mlme_get_mac(uint8_t mac[6]);
int rtw89_mlme_linked(void);
int rtw89_mlme_send_eth(const uint8_t *eth, size_t len);
void rtw89_mlme_poll_once(void);

/* scan.c */
int rtw89_mlme_set_channel(uint8_t ch);
void mlme_note_ap(const uint8_t *p, unsigned int len, bool probe_resp);

/* join.c */
int mlme_send_auth(const uint8_t *bssid);
int mlme_send_assoc(const struct mlme_ap *ap);
int mlme_send_deauth(const uint8_t *bssid);
int mlme_try_auth_assoc(const struct mlme_ap *ap, int attempt);
int mlme_vif_add(const struct mlme_ap *ap);
int mlme_vif_assoc(uint16_t aid);
int rtw89_mlme_connect(void);

/* eapol.c */
int mlme_send_eapol_start(const uint8_t *bssid);
int mlme_send_eapol(const uint8_t *eapol, size_t elen);
int mlme_send_msg2(void);
int mlme_send_msg4(uint64_t replay);
void mlme_parse_kdes(const uint8_t *kd, size_t len);
int mlme_install_key(const char *name, uint8_t keyidx, const uint8_t *key, uint8_t keylen, bool pairwise);
void mlme_handle_msg1(const uint8_t *e, unsigned int elen);
void mlme_handle_msg3(const uint8_t *e, unsigned int elen);

/* data.c */
int mlme_tx_ccmp(const uint8_t *da, const uint8_t *payload, size_t plen);
void mlme_deliver_eth(const uint8_t *p, unsigned int len, unsigned int llc_off, uint16_t proto);
void mlme_rx_data(const uint8_t *p, unsigned int len);

#endif /* DRIVER_WIFI_STATION_INTERNAL_H */
