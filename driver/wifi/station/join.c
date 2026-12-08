/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   join.c — auth/assoc/deauth、VIF/port、connect 编排
*/

#include "station_internal.h"

int mlme_send_auth(const uint8_t *bssid)
{
    uint8_t f[30];
    uint8_t *p = mlme_put_mgmt_hdr(f, 0xb0, 0x00, bssid);

    *p++ = 0;
    *p++ = 0; /* alg: open */
    *p++ = 1;
    *p++ = 0; /* transaction: 1 */
    *p++ = 0;
    *p++ = 0; /* status */

    return mlme_tx(f, (size_t)(p - f));
}


bool g_ht_enabled;
bool g_ba_established;
uint16_t g_ba_ssn;

int mlme_send_assoc(const struct mlme_ap *ap)
{
    uint8_t f[192];
    uint8_t *p = mlme_put_mgmt_hdr(f, 0x00, 0x00, ap->bssid);

    /* capab: ESS | ShortPreamble | Privacy(if RSN) */
    uint16_t capab = (uint16_t)(0x0021 | (ap->rsn_len ? 0x0010 : 0));
    *p++ = (uint8_t)(capab & 0xff);
    *p++ = (uint8_t)(capab >> 8);
    *p++ = 10;
    *p++ = 0; /* listen interval */

    *p++ = 0;
    *p++ = ap->ssid_len; /* SSID */
    memcpy(p, ap->ssid, ap->ssid_len);
    p += ap->ssid_len;

    *p++ = 1;
    *p++ = 4;
    *p++ = 0x82;
    *p++ = 0x84;
    *p++ = 0x8b;
    *p++ = 0x96;

    *p++ = 50;
    *p++ = 8;
    *p++ = 0x0c;
    *p++ = 0x12;
    *p++ = 0x18;
    *p++ = 0x24;
    *p++ = 0x30;
    *p++ = 0x48;
    *p++ = 0x60;
    *p++ = 0x6c;

    /* WMM Parameter IE（AP 需要 AC 参数） */
    *p++ = 221;
    *p++ = 24;
    *p++ = 0x00; *p++ = 0x50; *p++ = 0xf2; *p++ = 0x01;
    *p++ = 0x01; /* version */
    *p++ = 0x00; /* QoS info */
    *p++ = 0x00; /* reserved */
    *p++ = 0x03; *p++ = 0xa4; *p++ = 0x00; *p++ = 0x00; /* BE */
    *p++ = 0x27; *p++ = 0xa4; *p++ = 0x00; *p++ = 0x00; /* BK */
    *p++ = 0x42; *p++ = 0x43; *p++ = 0x5e; *p++ = 0x00; /* VI */
    *p++ = 0x62; *p++ = 0x32; *p++ = 0x2f; *p++ = 0x00; /* VO */
    *p++ = 0x00;

    /*
       STA 的 HT Capabilities IE（AP 在 beacon 里带 HT IE 才发）：
       20MHz only + SGI20，MCS0..7，不启用 A-MPDU（先测 HT 单帧）。
    */
    if (ap->ht_len) {
        *p++ = 45;
        *p++ = 26;
        *p++ = 0x62; /* HT cap: 20/40 + SGI20 + SGI40 */
        *p++ = 0x00;
        *p++ = 0x00; /* AMPDU params */
        *p++ = 0xff; /* MCS0..7 */
        *p++ = 0xff; /* MCS8..15: RX 2SS, TX still MCS7 */
        *p++ = 0x00;
        *p++ = 0x00;
        for (int i = 0; i < 12; i++)
            *p++ = 0;
        *p++ = 0x00;
        *p++ = 0x00; /* HT ext */
        for (int i = 0; i < 4; i++)
            *p++ = 0; /* TxBF */
        *p++ = 0x00; /* ASEL */
        g_ht_enabled = true;
    } else {
        g_ht_enabled = false;
    }

    if (ap->rsn_len) {
        *p++ = 48;
        *p++ = ap->rsn_len;
        memcpy(p, ap->rsn, ap->rsn_len);
        p += ap->rsn_len;
    }

    return mlme_tx(f, (size_t)(p - f));
}

int mlme_send_probe_req(void)
{
    static const uint8_t bcast[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
    uint8_t f[128];
    uint8_t *p = mlme_put_mgmt_hdr(f, 0x40, 0x00, bcast);
    size_t sl = strlen(rtw89_wpa_ssid);

    if (sl > 32)
        sl = 32;
    *p++ = 0; /* SSID IE */
    *p++ = (uint8_t)sl;
    memcpy(p, rtw89_wpa_ssid, sl);
    p += sl;
    *p++ = 1; /* supported rates */
    *p++ = 4;
    *p++ = 0x82;
    *p++ = 0x84;
    *p++ = 0x8b;
    *p++ = 0x96;

    int rc = mlme_tx(f, (size_t)(p - f));
    KLOG_INFO("[mlme] probe req '%s' rc=%d\n", rtw89_wpa_ssid, rc);
    return rc;
}

int mlme_send_addba_req(void)
{
    uint8_t f[64];
    uint8_t *p = mlme_put_mgmt_hdr(f, 0xd0, 0x00, g_mlme_target.bssid);

    *p++ = 3; /* category: Block Ack */
    *p++ = 0; /* action: ADDBA Request */
    *p++ = 1; /* dialog token */
    uint16_t params = (uint16_t)((1U << 1) | (0U << 2) | (64U << 6));
    *p++ = (uint8_t)(params & 0xff);
    *p++ = (uint8_t)(params >> 8);
    *p++ = 0;
    *p++ = 0; /* timeout */
    g_ba_ssn = (uint16_t)(g_seq & 0xfffU);
    uint16_t ssc = (uint16_t)(g_ba_ssn << 4);
    *p++ = (uint8_t)(ssc & 0xff);
    *p++ = (uint8_t)(ssc >> 8);

    return mlme_tx(f, (size_t)(p - f));
}

int mlme_send_addba_resp(uint8_t dialog, uint16_t params, uint16_t timeout)
{
    uint8_t f[64];
    uint8_t *p = mlme_put_mgmt_hdr(f, 0xd0, 0x00, g_mlme_target.bssid);

    *p++ = 3; /* category: Block Ack */
    *p++ = 1; /* action: ADDBA Response */
    *p++ = dialog;
    *p++ = 0;
    *p++ = 0; /* status: success */
    *p++ = (uint8_t)(params & 0xff);
    *p++ = (uint8_t)(params >> 8);
    *p++ = (uint8_t)(timeout & 0xff);
    *p++ = (uint8_t)(timeout >> 8);

    return mlme_tx(f, (size_t)(p - f));
}

int mlme_send_deauth(const uint8_t *bssid)
{
    uint8_t f[26];
    uint8_t *p = mlme_put_mgmt_hdr(f, 0xc0, 0x00, bssid);
    *p++ = 3;
    *p++ = 0; /* reason 3: STA leaving */
    return mlme_tx(f, (size_t)(p - f));
}

/*
   一次完整的 auth + assoc。auth/assoc 都可能偶发丢帧（尤其是刚上电、
   AP 还留着上一次关联状态时），调用方会重试；每次重试用新的
   sequence number。
*/
int mlme_try_auth_assoc(const struct mlme_ap *ap, int attempt)
{
    uint32_t rx0, mgmt0;
    int ret;

    g_mlme_stats.auth_ok = 0;
    g_mlme_stats.assoc_ok = 0;
    g_mlme_stats.auth_status = 0xffff;
    g_mlme_stats.assoc_status = 0xffff;

    rx0 = g_mlme_stats.rx_frames;
    mgmt0 = g_mlme_stats.rx_mgmt;
    ret = mlme_send_auth(ap->bssid);
    KLOG_INFO("[mlme] auth tx (attempt %d) -> %d\n", attempt, ret);
    if (ret)
        return ret;

    for (int i = 0; i < 25 && !g_mlme_stats.auth_ok; i++)
        mlme_poll(20);
    if (!g_mlme_stats.auth_ok) {
        KLOG_WARN("[mlme] auth timeout attempt %d status=0x%x rx=%u mgmt=%u\n", attempt, g_mlme_stats.auth_status,
                  g_mlme_stats.rx_frames - rx0, g_mlme_stats.rx_mgmt - mgmt0);
        return -ETIMEDOUT;
    }

    /* auth response 之后给 AP 的 auth 状态机/本机 H2C 一点时间 */
    mlme_poll(20);
    mlme_poll(20);

    rx0 = g_mlme_stats.rx_frames;
    mgmt0 = g_mlme_stats.rx_mgmt;
    ret = mlme_send_assoc(ap);
    KLOG_INFO("[mlme] assoc tx (attempt %d) -> %d\n", attempt, ret);
    if (ret)
        return ret;

    /* 750ms：AP 正常几毫秒就回；给重传/调度留余量 */
    for (int i = 0; i < 38 && !g_mlme_stats.assoc_ok; i++)
        mlme_poll(20);
    if (!g_mlme_stats.assoc_ok) {
        KLOG_WARN("[mlme] assoc timeout attempt %d status=0x%x rx=%u mgmt=%u assoc_rx=%u deauth=%u\n", attempt,
                  g_mlme_stats.assoc_status, g_mlme_stats.rx_frames - rx0, g_mlme_stats.rx_mgmt - mgmt0,
                  g_mlme_stats.assoc_rx, g_mlme_stats.deauth_rx);
        return -ETIMEDOUT;
    }
    return 0;
}

/*
   建最小 vif：等价于 mac80211 在 scan/auth 之前调 add_interface，
   再让 rtw89_mac_add_vif() 分配 mac_id、使能 port 0、把 SMA 写进地址 CAM。
   这里 net_type 是 NO_LINK（还没关联），auth response 的 ACK 只依赖 SMA。
*/
int mlme_vif_add(const struct mlme_ap *ap)
{
    struct rtw89_dev *rtwdev = g_mlme_dev;
    struct ieee80211_vif *vif;
    struct rtw89_vif *rtwvif;
    int ret;

    if (g_vif)
        return 0;

    vif = kzalloc(sizeof(*vif) + sizeof(*rtwvif), GFP_KERNEL);
    if (!vif)
        return -ENOMEM;

    vif->type = NL80211_IFTYPE_STATION;
    memcpy(vif->addr, rtwdev->efuse.addr, ETH_ALEN);
    memcpy(vif->bss_conf.bssid, ap->bssid, ETH_ALEN);
    vif->bss_conf.beacon_int = ap->bcn_int ? ap->bcn_int : 100;
    vif->bss_conf.dtim_period = ap->dtim ? ap->dtim : 2;
    vif->cfg.assoc = false;
    vif->cfg.aid = 0;

    rtwvif = (struct rtw89_vif *)vif->drv_priv;
    rtwvif->rtwdev = rtwdev;
    memcpy(rtwvif->mac_addr, rtwdev->efuse.addr, ETH_ALEN);
    memcpy(rtwvif->bssid, ap->bssid, ETH_ALEN);
    rtwvif->net_type = RTW89_NET_TYPE_NO_LINK;
    rtwvif->wifi_role = RTW89_WIFI_ROLE_STATION;
    rtwvif->self_role = RTW89_SELF_ROLE_CLIENT;
    rtwvif->port = 0;
    rtwvif->mac_idx = 0;
    rtwvif->phy_idx = 0;
    rtwvif->trigger = false;

    g_vif = vif;
    g_rtwvif = rtwvif;

    ret = rtw89_mac_add_vif(rtwdev, rtwvif);
    g_mlme_stats.vif_rc = (uint32_t)ret;
    g_mlme_stats.vif_port_cfg = rtw89_read32(rtwdev, rtw89_mac_reg_by_idx(R_AX_PORT_CFG_P0, 0));
    g_mlme_stats.vif_cam_ctrl = rtw89_read32(rtwdev, rtw89_mac_reg_by_idx(R_AX_ADDR_CAM_CTRL, 0));
    g_mlme_stats.vif_mac_id = rtwvif->mac_id;
    KLOG_INFO("[mlme] vif add: mac_id=%u port=%u rc=%d port_cfg=0x%08x cam_ctrl=0x%08x\n", rtwvif->mac_id, rtwvif->port,
              ret, g_mlme_stats.vif_port_cfg, g_mlme_stats.vif_cam_ctrl);

    if (ret) {
        g_vif = NULL;
        g_rtwvif = NULL;
        kfree(vif);
        return ret;
    }

    g_mlme_stats.vif_ok = 1;
    return 0;
}

/* 关联完成后：port 切 INFRA + AID，重发 join/cam，让固件激活该 mac_id。 */
int mlme_vif_assoc(uint16_t aid)
{
    struct rtw89_dev *rtwdev = g_mlme_dev;
    int ret, rc = 0;

    if (!g_vif || !g_rtwvif)
        return -ENODEV;

    g_vif->cfg.assoc = true;
    g_vif->cfg.aid = aid;
    g_rtwvif->net_type = RTW89_NET_TYPE_INFRA;
    g_rtwvif->trigger = false;

    ret = rtw89_mac_port_update(rtwdev, g_rtwvif);
    KLOG_INFO("[mlme] port update infra -> %d\n", ret);
    if (ret)
        rc = ret;

    ret = rtw89_fw_h2c_assoc_cmac_tbl(rtwdev, g_vif, NULL);
    KLOG_INFO("[mlme] h2c assoc cmac -> %d\n", ret);
    if (ret)
        rc = ret;

    ret = rtw89_fw_h2c_join_info(rtwdev, g_rtwvif, NULL, false);
    KLOG_INFO("[mlme] h2c join infra -> %d\n", ret);
    if (ret)
        rc = ret;

    ret = rtw89_fw_h2c_cam(rtwdev, g_rtwvif, NULL, NULL);
    KLOG_INFO("[mlme] h2c cam aid=%u -> %d\n", aid, ret);
    if (ret)
        rc = ret;

    ret = rtw89_fw_h2c_general_pkt(rtwdev, g_rtwvif->mac_id);
    KLOG_INFO("[mlme] h2c general pkt -> %d\n", ret);
    if (ret)
        rc = ret;

    g_mlme_stats.vif_port_cfg = rtw89_read32(rtwdev, rtw89_mac_reg_by_idx(R_AX_PORT_CFG_P0, 0));
    g_mlme_stats.vif_cam_ctrl = rtw89_read32(rtwdev, rtw89_mac_reg_by_idx(R_AX_ADDR_CAM_CTRL, 0));
    g_mlme_stats.vif_assoc_rc = (uint32_t)rc;
    return rc;
}

int rtw89_mlme_connect(void)
{
    struct rtw89_dev *rtwdev = g_mlme_dev;
    struct mlme_ap *ap = NULL;

    if (!rtwdev)
        return -1;

    /* 只连配置里的 SSID；找不到就失败，不退而求其次连别的 AP。 */
    for (int i = 0; i < g_ap_count; i++) {
        if (g_aps[i].ssid_len && strcmp((char *)g_aps[i].ssid, rtw89_wpa_ssid) == 0) {
            ap = &g_aps[i];
            break;
        }
    }
    if (!ap && rtw89_wpa_bssid_set) {
        for (int i = 0; i < g_ap_count; i++) {
            if (memcmp(g_aps[i].bssid, rtw89_wpa_bssid, 6) == 0) {
                ap = &g_aps[i];
                if (!ap->ssid_len) {
                    size_t sl = strlen(rtw89_wpa_ssid);
                    if (sl > 32) sl = 32;
                    memcpy(ap->ssid, rtw89_wpa_ssid, sl);
                    ap->ssid[sl] = 0;
                    ap->ssid_len = (uint8_t)sl;
                }
                break;
            }
        }
    }
    if (!ap) {
        KLOG_ERROR("[mlme] configured SSID '%s' not found (%d APs scanned)\n", rtw89_wpa_ssid, g_ap_count);
        return -ENOENT;
    }

    KLOG_INFO("[mlme] connecting: ssid=%s bssid=%02x:%02x:%02x:%02x:%02x:%02x ch=%u rsn=%u\n", ap->ssid, ap->bssid[0],
              ap->bssid[1], ap->bssid[2], ap->bssid[3], ap->bssid[4], ap->bssid[5], ap->ch, ap->rsn_len);

    memcpy(g_mlme_target.bssid, ap->bssid, 6);
    memcpy(g_mlme_target.ssid, ap->ssid, 33);
    rtw89_mlme_set_channel(ap->ch);

    /* 4-way 用的 RSN IE 先备好 */
    g_ap_rsn_len = ap->rsn_len;
    if (g_ap_rsn_len)
        memcpy(g_ap_rsn, ap->rsn, g_ap_rsn_len);

    /* 先把 MAC 地址/BSSID/port 交给硬件，否则单播帧不会被 ACK */
    int vret = mlme_vif_add(ap);
    if (vret)
        KLOG_ERROR("[mlme] vif setup failed: %d (ACK may stay broken)\n", vret);

    /*
       vif_add 里的 role/join/cam H2C 是异步的；紧接着发 auth/assoc
       偶尔会和固件处理撞车（现象：auth 正常，assoc tx 返回 0 但 AP
       不回 assoc response）。PMK 推导约 100ms，正好当 settle delay，
       放到 vif_add 之后，而不是之前。
    */
    if (!g_wpa.pmk_ready) {
        uint64_t t0 = (uint64_t)ktime_get_ns();
        wifi_wpa_derive_pmk(rtw89_wpa_ssid, rtw89_wpa_psk, g_wpa.pmk);
        g_wpa.pmk_ready = true;
        KLOG_INFO("[mlme] PMK derived in %llu us\n", (unsigned long long)(((uint64_t)ktime_get_ns() - t0) / 1000));
    }

    /* auth/assoc 都可能偶发丢帧；失败时 deauth 清 AP 侧旧状态再重试 */
    int ret = -ETIMEDOUT;
    for (int attempt = 1; attempt <= 3; attempt++) {
        ret = mlme_try_auth_assoc(ap, attempt);
        if (!ret)
            break;
        if (attempt == 3)
            break;
        KLOG_WARN("[mlme] connect attempt %d failed, deauth + retry\n", attempt);
        mlme_send_deauth(ap->bssid);
        for (int i = 0; i < 10; i++)
            mlme_poll(20);
        rtw89_mlme_set_channel(ap->ch);
    }
    if (ret) {
        KLOG_ERROR("[mlme] connect failed after retries\n");
        return ret;
    }

    KLOG_INFO("[mlme] associated: ssid=%s aid=%u\n", ap->ssid, g_mlme_stats.assoc_aid);

    int aret = mlme_vif_assoc((uint16_t)g_mlme_stats.assoc_aid);
    if (aret)
        KLOG_ERROR("[mlme] vif assoc update failed: %d\n", aret);

    int es = mlme_send_eapol_start();
    KLOG_INFO("[mlme] EAPOL-Start sent (%d)\n", es);

    /* 没有中断：关联后主动轮询 5s，等 AP 的 EAPOL msg1 */
    for (int i = 0; i < 250; i++)
        mlme_poll(20);
    KLOG_INFO("[mlme] 4-way: state=%u msg1=%u msg2_tx=%u msg3_rx=%u mic_ok=%u mic_bad=%u msg4_tx=%u\n",
              g_mlme_stats.wpa_state, g_mlme_stats.eapol_msg1, g_mlme_stats.eapol_msg2_tx, g_mlme_stats.eapol_msg3_rx,
              g_mlme_stats.eapol_mic_ok, g_mlme_stats.eapol_mic_bad, g_mlme_stats.eapol_msg4_tx);

    /*
       数据面交给 netif：net_init() 在 probe 之后注册 wifi_data_path RX
       callback；DHCP/ARP/ping 由网络栈走 wl0。这里不再做 ARP/DHCP 自检。
    */
    return 0;
}

