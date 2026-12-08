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
#include "vendor.h" /* vendored rtw89 头（core/reg/pci/mac/fw/cam/...） */
#include "security/wpa.h"
#include "driver/wifi_data_path.h"
#include "driver/wifi_station.h"

#define MLME_MAX_AP   64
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
    uint8_t ht_len; /* AP 的 HT Capabilities IE 长度（0 = 非 11n） */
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
extern bool g_ht_enabled;
extern uint8_t g_scan_ch;
extern bool g_ba_established;
extern uint16_t g_ba_ssn;
extern uint8_t g_tx_bmc;
int mlme_send_addba_req(void);
int mlme_send_probe_req(void);
int mlme_send_addba_resp(uint8_t dialog, uint16_t params, uint16_t timeout);

extern char rtw89_wpa_ssid[33];
extern char rtw89_wpa_psk[64];
extern uint8_t rtw89_wpa_bssid[6];
extern bool rtw89_wpa_bssid_set;

int wifi_station_config_load(void);

/*
   ── 运行期状态 ────────────────────────────────────────────────────

   以前这里是 40 多个独立的 uint32_t/uint8_t 全局：任何一个文件都能改，
   谁拥有它们、哪些是“只增计数器”、哪些是“最近一次采样”全靠命名猜。
   现在收成两个对象：

     g_mlme_stats  —— 计数器 + 最近一次 beacon 采样。只增（快照允许轻微
                     跳动），对外由 wifi_station_get_stats() 拷贝；
     g_mlme_target —— 当前关联目标 BSSID/SSID。connect 时写，TX/RX 只读。

   注意：这里刻意不加锁。原有语义就是“单写者 + 采样允许不一致”，加锁
   只会给 RX 热路径增加开销；需要一致性快照时用 get_stats()。
*/
struct mlme_stats {
    uint32_t rx_frames;
    uint32_t rx_mgmt;
    uint32_t rx_beacons;
    uint32_t rx_probe_resp;
    uint32_t auth_ok;
    uint32_t assoc_ok;
    uint32_t auth_status; /* 0xffff = 还没收到 auth response */
    uint32_t assoc_status;
    uint32_t assoc_aid;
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
    uint32_t vif_rc; /* 0xffff = 还没试过 add_vif */
    uint32_t vif_assoc_rc;
    uint32_t vif_mac_id; /* 0xff   = 还没分配 */
    uint32_t vif_port_cfg;
    uint32_t vif_cam_ctrl;
    uint8_t rx_bssid[6]; /* 最近一个 beacon/probe resp 的 BSSID */
    uint8_t rx_ssid[33];
};

struct mlme_target {
    uint8_t bssid[6];
    uint8_t ssid[33];
};

extern struct mlme_stats g_mlme_stats;
extern struct mlme_target g_mlme_target;

/* counters/snapshot 所有者：stats.c */
void wifi_station_get_stats(struct wifi_station_stats *out);

/* frame.c：802.11 帧头构造（纯字节操作 + 推进 g_seq） */
uint8_t *mlme_put_mgmt_hdr(uint8_t *p, uint8_t fc0, uint8_t fc1, const uint8_t *bssid);
uint8_t *mlme_put_data_hdr(uint8_t *p, uint8_t fc1, const uint8_t *bssid, const uint8_t *da);
uint8_t *mlme_put_data_hdr_qos(uint8_t *p, uint8_t fc1, const uint8_t *bssid, const uint8_t *da);
uint8_t *mlme_put_llc_snap(uint8_t *p, uint16_t ethertype);

/* station.c */
uint16_t mlme_be16(const uint8_t *p);
uint64_t mlme_be64(const uint8_t *p);
void mlme_put_be16(uint8_t *p, uint16_t v);
void mlme_put_be64(uint8_t *p, uint64_t v);
void rtw89_mlme_init(struct rtw89_dev *rtwdev);
void mlme_poll(int ms);
void wifi_station_rx_mgmt(const uint8_t *p, unsigned int len);
int mlme_tx(const uint8_t *buf, size_t len);
int mlme_tx_ex(const uint8_t *buf, size_t len, enum rtw89_core_tx_type type, uint8_t qsel);
int mlme_tx_ex_sec(const uint8_t *buf, size_t len, enum rtw89_core_tx_type type, uint8_t qsel, bool sec);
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
int mlme_send_eapol_start(void);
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
