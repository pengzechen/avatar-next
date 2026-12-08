/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   station.c — WiFi station 的状态、TX 服务、RX 分发和对外数据面入口

   scan/join/eapol/data 分在同目录的 scan.c/join.c/eapol.c/data.c；
   这里保留跨阶段共享的 TX helper、poll、状态定义和公开接口。
*/

#include "station_internal.h"

char rtw89_wpa_ssid[33];
char rtw89_wpa_psk[64];
uint8_t rtw89_wpa_bssid[6];
bool rtw89_wpa_bssid_set;

/* controller/scan state */
struct rtw89_dev *g_mlme_dev;
wifi_data_path_rx_cb_t g_link_rx_cb;
void *g_link_rx_ctx;
struct mlme_ap g_aps[MLME_MAX_AP];
int g_ap_count;
uint16_t g_seq;
uint8_t g_ch;
struct ieee80211_channel g_chan;
struct cfg80211_chan_def g_chandef;

/* vif/assoc state */
struct ieee80211_vif *g_vif;
struct rtw89_vif *g_rtwvif;

/* WPA state */
struct mlme_wpa g_wpa;
uint8_t g_ap_rsn[MLME_RSN_MAX];
uint8_t g_ap_rsn_len;

uint16_t mlme_be16(const uint8_t *p)
{
    return (uint16_t)((p[0] << 8) | p[1]);
}

uint64_t mlme_be64(const uint8_t *p)
{
    uint64_t v = 0;

    for (int i = 0; i < 8; i++)
        v = (v << 8) | p[i];
    return v;
}

void mlme_put_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

void mlme_put_be64(uint8_t *p, uint64_t v)
{
    for (int i = 0; i < 8; i++)
        p[i] = (uint8_t)(v >> (56 - 8 * i));
}

void rtw89_mlme_init(struct rtw89_dev *rtwdev)
{
    g_mlme_dev = rtwdev;
}

/*
   软件 TX 选速：只对 DATA 帧生效（管理帧仍用固定低速率）。
   RSSI 来自 core 的 to_self PPDU 上报，做 1/4 EWMA 平滑；AP 的
   Supported/Extended Supported Rates 已包含 OFDM 6..54，所以非 HT
   关联下用 OFDM 阶梯是合法的。
*/
static s8 g_tx_rssi = -70;
static uint16_t g_tx_data_rate;
uint8_t g_tx_ampdu_num;
uint8_t g_tx_bmc;

static uint16_t mlme_pick_data_rate(void)
{
    s8 rssi = rtw89_last_rssi_dbm;
    uint16_t rate;
    uint32_t mbps;

    if (rssi < 0 && rssi > -100)
        g_tx_rssi = (s8)((g_tx_rssi * 3 + rssi) / 4);

    if (g_ht_enabled) {
        /* 4-way/EAPOL 阶段用 1SS MCS7，BA 建立后再上 2SS MCS15 */
        rate = g_ba_established ? RTW89_HW_RATE_MCS15 : RTW89_HW_RATE_MCS7;
        mbps = g_ba_established ? 130 : 65;
    } else if (g_tx_rssi >= -50) {
        rate = RTW89_HW_RATE_OFDM54; mbps = 54;
    } else if (g_tx_rssi >= -58) {
        rate = RTW89_HW_RATE_OFDM48; mbps = 48;
    } else if (g_tx_rssi >= -66) {
        rate = RTW89_HW_RATE_OFDM36; mbps = 36;
    } else if (g_tx_rssi >= -74) {
        rate = RTW89_HW_RATE_OFDM24; mbps = 24;
    } else if (g_tx_rssi >= -82) {
        rate = RTW89_HW_RATE_OFDM12; mbps = 12;
    } else {
        rate = RTW89_HW_RATE_OFDM6; mbps = 6;
    }

    /* 非 HT 仍封顶 36M；HT 用 MCS7。 */
    if (!g_ht_enabled && rate > RTW89_HW_RATE_OFDM36) {
        rate = RTW89_HW_RATE_OFDM36;
        mbps = 36;
    }

    if (rate != g_tx_data_rate) {
        if (g_ht_enabled)
            KLOG_INFO("[wifi] tx data rate -> HT MCS7\n");
        else
            KLOG_INFO("[wifi] tx data rate -> OFDM%u (rssi=%d dBm)\n", mbps, g_tx_rssi);
        g_tx_data_rate = rate;
    }
    return rate;
}

int mlme_tx_ex_sec(const uint8_t *buf, size_t len, enum rtw89_core_tx_type type, uint8_t qsel, bool sec)
{
    struct rtw89_dev *rtwdev = g_mlme_dev;

    if (!rtwdev)
        return -1;

    struct sk_buff *skb = alloc_skb((unsigned int)len, 0);
    if (!skb)
        return -ENOMEM;
    skb_put_data(skb, buf, (unsigned int)len);

    struct rtw89_core_tx_request req = { 0 };
    req.skb = skb;
    req.tx_type = type;
    req.desc_info.pkt_size = (uint16_t)len;
    req.desc_info.seq = g_seq;
    req.desc_info.is_bmc = g_tx_bmc ? true : false;
    req.desc_info.wd_page = true;
    req.desc_info.qsel = qsel;
    req.desc_info.mac_id = g_rtwvif ? g_rtwvif->mac_id : 0;
    req.desc_info.sec_en = sec;
    req.desc_info.hdr_llc_len = (uint8_t)((((buf[0] | (buf[1] << 8)) >> 4) & 0x8) ? 13 : 12);
    if (sec) {
        req.desc_info.sec_keyid = g_tx_bmc ? g_wpa.gtk_keyidx : g_wpa.ptk_keyidx;
        req.desc_info.sec_type = RTW89_SEC_KEY_TYPE_CCMP128;
        req.desc_info.sec_cam_idx = g_wpa.ptk_sec_cam_idx;
    }
    req.desc_info.ch_dma = rtw89_core_get_ch_dma(rtwdev, req.desc_info.qsel);
    req.desc_info.port = g_rtwvif ? g_rtwvif->port : 0;
    req.desc_info.hw_ssn_sel = RTW89_MGMT_HW_SSN_SEL;
    req.desc_info.hw_seq_mode = RTW89_MGMT_HW_SEQ_MODE;
    req.desc_info.en_wd_info = true;
    req.desc_info.use_rate = true;
    req.desc_info.dis_data_fb = true;
    if (type == RTW89_CORE_TX_TYPE_DATA)
        req.desc_info.data_rate = mlme_pick_data_rate();
    else
        req.desc_info.data_rate = g_ch <= 14 ? RTW89_HW_RATE_CCK1 : RTW89_HW_RATE_OFDM6;

    if (type == RTW89_CORE_TX_TYPE_DATA && g_tx_ampdu_num && g_ba_established) {
        req.desc_info.agg_en = true;
        req.desc_info.ampdu_num = g_tx_ampdu_num;
        req.desc_info.ampdu_density = 0;
    }

    uint32_t cnt = rtw89_hci_check_and_reclaim_tx_resource(rtwdev, req.desc_info.ch_dma);
    if (cnt == 0) {
        kfree_skb(skb);
        return -ENOSPC;
    }

    int ret = rtw89_hci_tx_write(rtwdev, &req);
    if (ret) {
        kfree_skb(skb);
        return ret;
    }
    rtw89_hci_tx_kick_off(rtwdev, req.desc_info.ch_dma);
    return 0;
}

uint16_t wifi_station_tx_rate(void)
{
    return g_tx_data_rate;
}

int mlme_tx_ex(const uint8_t *buf, size_t len, enum rtw89_core_tx_type type, uint8_t qsel)
{
    return mlme_tx_ex_sec(buf, len, type, qsel, false);
}

int mlme_tx(const uint8_t *buf, size_t len)
{
    return mlme_tx_ex(buf, len, RTW89_CORE_TX_TYPE_MGMT, RTW89_TX_QSEL_B0_MGMT);
}

void mlme_poll(int ms)
{
    struct rtw89_dev *rtwdev = g_mlme_dev;

    if (!rtwdev)
        return;
    for (int i = 0; i < ms / 20; i++) {
        if (rtwdev->hci.ops && rtwdev->hci.ops->napi_poll)
            rtwdev->hci.ops->napi_poll(&rtwdev->napi, 64);
        msleep(20);
    }
}

void wifi_station_rx_mgmt(const uint8_t *p, unsigned int len)
{
    if (len < 24)
        return;

    uint16_t fc = (uint16_t)(p[0] | (p[1] << 8));
    uint8_t type = (uint8_t)((fc >> 2) & 3);
    uint8_t subtype = (uint8_t)((fc >> 4) & 0xf);

    g_mlme_stats.rx_frames++;
    if (type == 0)
        g_mlme_stats.rx_mgmt++;

    /* ADDBA Request from AP (AP -> STA aggregation): respond and enable RX BA. */
    if (subtype == 0x0d && len >= 33 && p[24] == 3 && p[25] == 0) {
        uint8_t dialog = p[26];
        uint16_t params = (uint16_t)(p[27] | (p[28] << 8));
        uint16_t timeout = (uint16_t)(p[29] | (p[30] << 8));
        uint8_t tid = (uint8_t)((params >> 2) & 0xf);
        uint16_t ssn = (uint16_t)(((p[31] | (p[32] << 8)) >> 4) & 0xfff);

        mlme_send_addba_resp(dialog, params, timeout);
        KLOG_WARN("[mlme] ADDBA req: tid=%u buf=%u ssn=%u -> resp\n", tid, (unsigned)(params >> 6), ssn);
        return;
    }

    /* ADDBA Response: category 3, action 1, dialog 1, status 0 */
    if (subtype == 0x0d && len >= 29 && p[24] == 3 && p[25] == 1 && p[26] == 1) {
        uint16_t status = (uint16_t)(p[27] | (p[28] << 8));
        if (status == 0) {
            static struct rtw89_sta ap_sta;
            struct ieee80211_ampdu_params params = {
                .action = 0,
                .tid = 0,
                .ssn = g_ba_ssn,
                .buf_size = 64,
            };

            g_ba_established = true;
            ap_sta.rtwdev = g_mlme_dev;
            ap_sta.rtwvif = g_rtwvif;
            ap_sta.mac_id = 0;
            INIT_LIST_HEAD(&ap_sta.ba_cam_list);
            extern int rtw89_fw_h2c_ba_cam(struct rtw89_dev *, struct rtw89_sta *, bool,
                                           struct ieee80211_ampdu_params *);
            if (g_mlme_dev)
                mutex_lock(&g_mlme_dev->mutex);
            int h2c = g_mlme_dev ? rtw89_fw_h2c_ba_cam(g_mlme_dev, &ap_sta, true, &params) : -1;
            if (g_mlme_dev)
                mutex_unlock(&g_mlme_dev->mutex);
            KLOG_WARN("[mlme] BA CAM h2c=%d ssn=%u\n", h2c, g_ba_ssn);
        }
        KLOG_WARN("[mlme] ADDBA response: status=%u\n", status);
    }

    if (type == 2) {
        mlme_rx_data(p, len);
        return;
    }

    switch (subtype) {
    case 8: /* beacon */
        mlme_note_ap(p, len, false);
        break;
    case 5: /* probe response */
        mlme_note_ap(p, len, true);
        break;
    case 12: /* deauth */
    case 10: /* disassoc */
        if (len >= 26 && memcmp(p + 4, g_mlme_dev->efuse.addr, 6) == 0) {
            uint16_t reason = (uint16_t)(p[24] | (p[25] << 8));
            g_mlme_stats.deauth_rx++;
            if (g_mlme_stats.deauth_rx <= 4)
                KLOG_WARN("[mlme] %s from %02x:%02x:%02x:%02x:%02x:%02x reason=%u\n",
                          subtype == 12 ? "deauth" : "disassoc", p[10], p[11], p[12], p[13], p[14], p[15], reason);
        }
        break;
    case 11: /* auth */
        if (len >= 30 && memcmp(p + 4, g_mlme_dev->efuse.addr, 6) == 0) {
            uint16_t alg = (uint16_t)(p[24] | (p[25] << 8));
            uint16_t trans = (uint16_t)(p[26] | (p[27] << 8));
            uint16_t status = (uint16_t)(p[28] | (p[29] << 8));
            if (alg == 0 && trans == 2) {
                g_mlme_stats.auth_status = status;
                g_mlme_stats.auth_rx++;
                if (g_mlme_stats.auth_rx <= 10)
                    KLOG_INFO("[mlme] auth rsp#%u: fc=0x%04x retry=%u status=%u\n", g_mlme_stats.auth_rx, fc,
                              !!(fc & 0x0800), status);
                if (status == 0)
                    g_mlme_stats.auth_ok = 1;
            }
        }
        break;
    case 1: /* assoc response */
        if (len >= 30) {
            uint16_t status = (uint16_t)(p[26] | (p[27] << 8));
            uint16_t aid = (uint16_t)(p[28] | (p[29] << 8));
            bool mine = memcmp(p + 4, g_mlme_dev->efuse.addr, 6) == 0;

            g_mlme_stats.assoc_rx++;
            if (g_mlme_stats.assoc_rx <= 10)
                KLOG_INFO(
                    "[mlme] assoc rsp#%u: fc=0x%04x retry=%u status=%u aid=%u mine=%u a1=%02x:%02x:%02x:%02x:%02x:%02x a2=%02x:%02x:%02x:%02x:%02x:%02x\n",
                    g_mlme_stats.assoc_rx, fc, !!(fc & 0x0800), status, aid & 0x3fff, mine ? 1 : 0, p[4], p[5], p[6], p[7],
                    p[8], p[9], p[10], p[11], p[12], p[13], p[14], p[15]);
            if (!mine)
                break;

            g_mlme_stats.assoc_status = status;
            if (status == 0) {
                g_mlme_stats.assoc_ok = 1;
                g_mlme_stats.assoc_aid = aid & 0x3fff;
            }
        }
        break;
    default:
        break;
    }
}

/* ── 给 net/lwip_port/netif_wifi.c 的数据面接口 ───────────────── */

int rtw89_mlme_get_mac(uint8_t mac[6])
{
    if (!g_mlme_dev)
        return -1;
    memcpy(mac, g_mlme_dev->efuse.addr, 6);
    return 0;
}

int rtw89_mlme_linked(void)
{
    return (g_wpa.state == 4 && g_wpa.ptk_installed && g_vif && g_rtwvif) ? 1 : 0;
}

int rtw89_mlme_send_eth(const uint8_t *eth, size_t len)
{
    uint8_t payload[8 + 1514];
    size_t plen;

    if (!rtw89_mlme_linked())
        return -1;
    if (!eth || len < 14 || len > 1514)
        return -1;

    plen = len - 14;
    (void)mlme_put_llc_snap(payload, (uint16_t)((eth[12] << 8) | eth[13]));
    memcpy(payload + 8, eth + 14, plen);

    /* ToDS：addr3 = 以太网目的地址，addr1 = BSSID（见 mlme_tx_ccmp） */
    int ret = mlme_tx_ccmp(eth, payload, 8 + plen);

    if (ret) {
        g_mlme_stats.tx_eth_err++;
        if (ret == -ENOMEM)
            g_mlme_stats.tx_eth_enomem++;
        else if (ret == -ENOSPC)
            g_mlme_stats.tx_eth_enospc++;
        else
            g_mlme_stats.tx_eth_eother++;
        if (g_mlme_stats.tx_eth_err <= 32)
            KLOG_WARN("[mlme] tx eth ERR %d type=0x%04x len=%u\n", ret, (eth[12] << 8) | eth[13], (unsigned)len);
    } else {
        g_mlme_stats.tx_eth_ok++;
        if (g_mlme_stats.tx_eth_ok <= 8)
            KLOG_INFO("[mlme] tx eth #%u type=0x%04x len=%u dst=%02x:%02x:%02x:%02x:%02x:%02x\n", g_mlme_stats.tx_eth_ok,
                      (eth[12] << 8) | eth[13], (unsigned)len, eth[0], eth[1], eth[2], eth[3], eth[4], eth[5]);
    }
    return ret;
}

/* net-poll 每轮调用一次；不能睡，只把 RX 环里的帧处理掉 */
void rtw89_mlme_poll_once(void)
{
    struct rtw89_dev *rtwdev = g_mlme_dev;

    if (!rtwdev)
        return;
    if (rtwdev->hci.ops && rtwdev->hci.ops->napi_poll)
        rtwdev->hci.ops->napi_poll(&rtwdev->napi, 16);
}

/* ── 数据面窄接口（给 net/lwip_port/netif_wifi.c；不暴露 lwIP） ── */

int wifi_data_path_register_rx(wifi_data_path_rx_cb_t cb, void *ctx)
{
    g_link_rx_cb = cb;
    g_link_rx_ctx = ctx;
    return 0;
}

int wifi_data_path_get_mac(uint8_t mac[6])
{
    return rtw89_mlme_get_mac(mac);
}

int wifi_data_path_is_ready(void)
{
    return rtw89_mlme_linked();
}

#define TX_AGG_FRAMES 16

struct tx_pending {
    uint16_t len;
    uint8_t data[1514];
};

static struct tx_pending g_txq[TX_AGG_FRAMES];
static int g_txq_n;

static void mlme_txq_flush(void)
{
    int n = g_txq_n;

    if (n <= 0)
        return;

    g_tx_ampdu_num = (n >= 2) ? (uint8_t)(n - 1) : 0;
    g_txq_n = 0;
    for (int i = 0; i < n; i++)
        rtw89_mlme_send_eth(g_txq[i].data, g_txq[i].len);
    g_tx_ampdu_num = 0;
}

#define TX_RATE_BPS   (6ULL * 1024ULL * 1024ULL)
#define TX_BURST      (32ULL * 1024ULL)

static uint64_t g_tx_tokens;
static uint64_t g_tx_tokens_ns;

int wifi_tx_try_reserve(size_t len)
{
    uint64_t now = timer_get_ns();

    if (!g_tx_tokens_ns) {
        g_tx_tokens_ns = now;
        g_tx_tokens = TX_BURST;
    } else {
        g_tx_tokens += (now - g_tx_tokens_ns) * TX_RATE_BPS / 1000000000ULL;
        if (g_tx_tokens > TX_BURST)
            g_tx_tokens = TX_BURST;
        g_tx_tokens_ns = now;
    }
    if (g_tx_tokens < len)
        return -ENOSPC;
    g_tx_tokens -= len;
    return 0;
}

int wifi_data_path_transmit(const uint8_t *frame, size_t len)
{
    if (!frame || len < 14 || len > 1514)
        return -1;

    /* 小帧（TCP ACK/ARP）不进聚合队列：A-MPDU 对小帧收益低，还会增加延迟。 */
    if (len < 128)
        return rtw89_mlme_send_eth(frame, len);

    if (g_txq_n >= TX_AGG_FRAMES)
        mlme_txq_flush();

    g_txq[g_txq_n].len = (uint16_t)len;
    memcpy(g_txq[g_txq_n].data, frame, len);
    g_txq_n++;

    if (g_txq_n >= TX_AGG_FRAMES)
        mlme_txq_flush();

    return 0;
}

void wifi_data_path_flush(void)
{
    mlme_txq_flush();
}

void rtw89_pci_irq_service(void);
bool rtw89_pci_irq_take(void);

/*
   RX/TX 事件由 MSI 唤醒，但 beacon/管理帧仍需要兜底轮询：
   - 有中断：立即 service + napi_poll；
   - 无中断：最多每 10ms 轮询一次，避免打断链路上行/下行时延迟过大。
   这样把原来“每轮 net-poll 都扫一遍 DMA 环”降为“事件驱动 + 10ms 兜底”。
*/
void wifi_data_path_poll(void)
{
    static uint64_t last_poll_ns;
    static uint64_t last_flush_ns;
    uint64_t now = timer_get_ns();
    bool seen = rtw89_pci_irq_take();

    if (g_txq_n && (now - last_flush_ns) >= 2ULL * 1000ULL * 1000ULL) {
        last_flush_ns = now;
        mlme_txq_flush();
    }

    if (!seen && (now - last_poll_ns) < 10ULL * 1000ULL * 1000ULL)
        return;

    last_poll_ns = now;
    rtw89_pci_irq_service();
    rtw89_mlme_poll_once();
}

int wifi_station_start(void *hw)
{
    static const uint8_t chans[] = { 1, 6, 11, 36, 149 };
    struct rtw89_dev *rtwdev = hw;

    if (!rtwdev || !rtwdev->chip || !rtwdev->chip->ops)
        return -1;

    int cfg_rc = wifi_station_config_load();
    if (cfg_rc) {
        KLOG_ERROR("[wifi] station start aborted: config load failed (%d)\n", cfg_rc);
        return cfg_rc;
    }

    rtw89_mlme_init(rtwdev);

    /*
       默认 filter 带 B_AX_A_BCN_CHK_EN，未关联时会把 beacon 按 A1/BSSID
       校验后丢掉。扫描/收 beacon 先清掉它，并打开 sniffer 模式；关联
       成功后再恢复默认 filter，避免 sniffer 把所有 BSS 的帧都送进
       net-poll（实测会占掉 1000+ 帧/秒，是 RX 吞吐的主要干扰源）。
    */
    uint32_t orig_fltr = rtwdev->hal.rx_fltr;
    uint32_t fltr = rtwdev->hal.rx_fltr & ~(B_AX_A_BCN_CHK_EN | B_AX_A_UC_CAM_MATCH | B_AX_A_BC_CAM_MATCH);
    fltr |= B_AX_SNIFFER_MODE;
    rtwdev->hal.rx_fltr = fltr;
    rtw89_write32(rtwdev, R_AX_RX_FLTR_OPT, fltr);

    for (unsigned c = 0; c < sizeof(chans) / sizeof(chans[0]); c++) {
        uint8_t ch = chans[c];
        struct wifi_station_stats st;
        uint32_t before;

        wifi_station_get_stats(&st);
        before = st.rx_beacons;
        rtw89_mlme_set_channel(ch);
        g_scan_ch = ch;
        mlme_send_probe_req();

        for (int i = 0; i < 15; i++) {
            if ((i % 5) == 0)
                mlme_send_probe_req();
            if (rtwdev->hci.ops && rtwdev->hci.ops->napi_poll)
                rtwdev->hci.ops->napi_poll(&rtwdev->napi, 64);
            msleep(20);
        }

        wifi_station_get_stats(&st);
        KLOG_INFO("[wifi] ch%u: +%u beacons (total %u), probe_resp=%u, aps=%d, frames=%u\n", ch,
                  st.rx_beacons - before, st.rx_beacons, st.rx_probe_resp, g_ap_count, st.rx_frames);
    }

    int rc = rtw89_mlme_connect();
    if (rc == 0) {
        mlme_send_addba_req();
        for (int i = 0; i < 10 && !g_ba_established; i++) {
            if (rtwdev->hci.ops && rtwdev->hci.ops->napi_poll)
                rtwdev->hci.ops->napi_poll(&rtwdev->napi, 64);
            msleep(10);
        }
        KLOG_WARN("[mlme] ADDBA: established=%u\n", g_ba_established ? 1U : 0U);
        rtwdev->hal.rx_fltr = orig_fltr;
        rtw89_write32(rtwdev, R_AX_RX_FLTR_OPT, orig_fltr);
        KLOG_INFO("[wifi] RX filter restored after join: 0x%08x\n", orig_fltr);
    }
    return rc;
}
