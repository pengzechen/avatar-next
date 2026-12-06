/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   mlme.c — 自研 scan/auth/assoc（M3）

   不依赖 mac80211：beacon/probe response 进 AP 表，主动发 probe request、
   auth（open system）、assoc request，自己处理 response。
   WPA2 的 4-way 握手留给 M4。

   发送路径复用 rtw89 的 HCI：手工填 struct rtw89_core_tx_request 的
   desc_info（qsel=B0_MGMT、CCK1/OFDM6、WD page），然后 tx_write + kick_off。
*/

#include "rtw89_os.h"
#include "core.h"
#include "reg.h"
#include "chan.h"
#include "pci.h"
#include "mac.h"
#include "fw.h"
#include "cam.h"
#include "wpa.h"
#include "driver/wifi_link.h"

/* M4 配置：yeteng-AAA1 / 1234567890 */
const char rtw89_wpa_ssid[] = "yeteng-AAA1";
const char rtw89_wpa_psk[] = "1234567890";

#define MLME_MAX_AP 16
#define MLME_RSN_MAX 96

struct mlme_ap {
    u8 bssid[6];
    u8 ssid[33];
    u8 ssid_len;
    u8 ch;
    u8 band;
    u16 capab;
    u16 bcn_int;
    u8 dtim;
    u8 rsn[MLME_RSN_MAX];
    u8 rsn_len;
    bool valid;
};

static struct rtw89_dev *g_mlme_dev;
static wifi_link_rx_cb_t g_link_rx_cb;
static void *g_link_rx_ctx;
static struct mlme_ap g_aps[MLME_MAX_AP];
static int g_ap_count;
static u16 g_seq;
static u8 g_ch;

static struct ieee80211_channel g_chan;
static struct cfg80211_chan_def g_chandef;

u32 rtw89_rx_frames;
u32 rtw89_mgmt_rx;
u32 rtw89_rx_beacons;
u32 rtw89_rx_probe_resp;
u32 rtw89_auth_ok;
u32 rtw89_assoc_ok;
u32 rtw89_auth_status = 0xffff;
u32 rtw89_assoc_status = 0xffff;
u32 rtw89_assoc_aid;
u32 rtw89_eapol_rx;
u32 rtw89_rx_data_frames;
u32 rtw89_rx_to_me;
u32 rtw89_rx_protected;
u32 rtw89_rx_llc_ok;
u32 rtw89_rx_llc_bad;
u32 rtw89_rx_to_stack;
u32 rtw89_rx_arp;
u32 rtw89_tx_eth_ok;
u32 rtw89_tx_eth_err;
u32 rtw89_tx_eth_enomem;
u32 rtw89_tx_eth_enospc;
u32 rtw89_tx_eth_eother;
u32 rtw89_eapol_msg1;
u32 rtw89_auth_rx;
u32 rtw89_assoc_rx;
u32 rtw89_deauth_rx;
u8 rtw89_rx_bssid[6];
u8 rtw89_rx_ssid[33];
u8 rtw89_mlme_bssid[6];
u8 rtw89_mlme_ssid[33];

/*
   M4：最小 vif 上下文。

   绕过 mac80211 之后，硬件层从来没有拿到过"我们的 MAC 地址 + BSSID +
   AID + 端口"这组信息；地址 CAM 里没有 SMA，MAC 不会替我们 ACK 单播帧，
   AP 只能反复重传 auth/assoc response。这里按上游 add_interface →
   bss_info_changed(assoc) 的顺序把 `struct rtw89_vif` 喂给
   rtw89_mac_add_vif() / rtw89_fw_h2c_*()，让固件去写地址 CAM 并激活 port 0。
*/
static struct ieee80211_vif *g_vif;
static struct rtw89_vif *g_rtwvif;
u32 rtw89_vif_ok;
u32 rtw89_vif_rc = 0xffff;
u32 rtw89_vif_port_cfg;
u32 rtw89_vif_cam_ctrl;
u32 rtw89_vif_mac_id = 0xff;
u32 rtw89_vif_assoc_rc = 0xffff;

/* ── M4：WPA2-PSK 4-way 状态 ───────────────────────────────────── */
#define MLME_EAPOL_MAX 512

struct mlme_wpa {
    u8 pmk[32];
    u8 ptk[64];
    u8 anonce[32];
    u8 snonce[32];
    u8 gtk[32];
    u8 gtk_len;
    u8 gtk_keyidx;
    u8 state;            /* 0 idle, 1 msg1, 2 msg2 sent, 3 msg3, 4 msg4 sent */
    u8 ptk_keyidx;       /* addr CAM 里的单播 key 槽（0/1） */
    u8 ptk_sec_cam_idx;  /* 真正写进硬件 sec CAM 的索引（TX 描述符用） */
    bool pmk_ready;
    bool ptk_installed;
    bool gtk_installed;
    u64 replay;
    u64 tx_pn;
};

static struct mlme_wpa g_wpa;
static u8 g_ap_rsn[MLME_RSN_MAX];
static u8 g_ap_rsn_len;

u32 rtw89_eapol_msg2_tx;
u32 rtw89_eapol_msg3_rx;
u32 rtw89_eapol_msg4_tx;
u32 rtw89_eapol_mic_ok;
u32 rtw89_eapol_mic_bad;
u32 rtw89_wpa_state;

static u16 mlme_be16(const u8 *p)
{
    return (u16)((p[0] << 8) | p[1]);
}

static u64 mlme_be64(const u8 *p)
{
    u64 v = 0;

    for (int i = 0; i < 8; i++)
        v = (v << 8) | p[i];
    return v;
}

static void mlme_put_be16(u8 *p, u16 v)
{
    p[0] = (u8)(v >> 8);
    p[1] = (u8)v;
}

static void mlme_put_be64(u8 *p, u64 v)
{
    for (int i = 0; i < 8; i++)
        p[i] = (u8)(v >> (56 - 8 * i));
}

void rtw89_mlme_init(struct rtw89_dev *rtwdev)
{
    g_mlme_dev = rtwdev;
}

int rtw89_mlme_set_channel(u8 ch)
{
    struct rtw89_dev *rtwdev = g_mlme_dev;
    enum rtw89_band band = ch >= 36 ? RTW89_BAND_5G : RTW89_BAND_2G;
    struct rtw89_chan chan;

    if (!rtwdev)
        return -1;

    rtw89_chan_create(&chan, ch, ch, band, RTW89_CHANNEL_WIDTH_20);

    /* rtw89_core_update_rx_status() 会解引用 chandef->chan */
    g_chan.center_freq = (int)chan.freq;
    g_chan.band = (band == RTW89_BAND_5G) ? NL80211_BAND_5GHZ : NL80211_BAND_2GHZ;
    g_chandef.chan = &g_chan;
    g_chandef.width = NL80211_CHAN_WIDTH_20_NOHT;
    g_chandef.center_freq1 = chan.freq;
    rtw89_config_entity_chandef(rtwdev, RTW89_SUB_ENTITY_0, &g_chandef);

    bool band_changed = rtw89_assign_entity_chan(rtwdev, RTW89_SUB_ENTITY_0, &chan);
    if (rtwdev->chip->ops->set_channel)
        rtwdev->chip->ops->set_channel(rtwdev, &chan, RTW89_MAC_0, RTW89_PHY_0);
    if (band_changed)
        rtw89_chip_rfk_band_changed(rtwdev, RTW89_PHY_0);
    rtw89_chip_rfk_channel(rtwdev);

    g_ch = ch;
    return 0;
}

static int mlme_tx_ex_sec(const u8 *buf, size_t len, enum rtw89_core_tx_type type, u8 qsel,
                          bool sec)
{
    struct rtw89_dev *rtwdev = g_mlme_dev;

    if (!rtwdev)
        return -1;

    struct sk_buff *skb = alloc_skb((unsigned int)len, 0);
    if (!skb)
        return -ENOMEM;
    skb_put_data(skb, buf, (unsigned int)len);

    struct rtw89_core_tx_request req = {0};
    req.skb = skb;
    req.tx_type = type;
    req.desc_info.pkt_size = (u16)len;
    req.desc_info.seq = g_seq;
    req.desc_info.is_bmc = false;
    req.desc_info.wd_page = true;
    req.desc_info.qsel = qsel;
    req.desc_info.mac_id = g_rtwvif ? g_rtwvif->mac_id : 0;
    req.desc_info.sec_en = sec;
    req.desc_info.hdr_llc_len = (u8)((((buf[0] | (buf[1] << 8)) >> 4) & 0x8) ? 13 : 12);
    if (sec) {
        req.desc_info.sec_keyid = g_wpa.ptk_keyidx;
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
    req.desc_info.data_rate = g_ch <= 14 ? RTW89_HW_RATE_CCK1 : RTW89_HW_RATE_OFDM6;

    u32 cnt = rtw89_hci_check_and_reclaim_tx_resource(rtwdev, req.desc_info.ch_dma);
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

static int mlme_tx_ex(const u8 *buf, size_t len, enum rtw89_core_tx_type type, u8 qsel)
{
    return mlme_tx_ex_sec(buf, len, type, qsel, false);
}

static int mlme_tx(const u8 *buf, size_t len)
{
    return mlme_tx_ex(buf, len, RTW89_CORE_TX_TYPE_MGMT, RTW89_TX_QSEL_B0_MGMT);
}

static int mlme_send_eapol_start(const u8 *bssid)
{
    u8 f[64]; u8 *p = f;
    *p++=0x08; *p++=0x01; *p++=0; *p++=0;
    memcpy(p,bssid,6); p+=6;
    memcpy(p,g_mlme_dev->efuse.addr,6); p+=6;
    memcpy(p,bssid,6); p+=6;
    *p++=(u8)((g_seq<<4)&0xff); *p++=(u8)((g_seq<<4)>>8); g_seq++;
    *p++=0xaa;*p++=0xaa;*p++=0x03;*p++=0;*p++=0;*p++=0;*p++=0x88;*p++=0x8e;
    *p++=2;*p++=1;*p++=0;*p++=0;
    return mlme_tx_ex(f,(size_t)(p-f),RTW89_CORE_TX_TYPE_DATA,RTW89_TX_QSEL_BE_0);
}

static void mlme_poll(int ms)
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

static void mlme_note_ap(const u8 *p, unsigned int len, bool probe_resp)
{
    if (len < 36)
        return;

    const u8 *bssid = p + 16;
    const u8 *ie = p + 36;
    const u8 *end = p + len;
    u8 ssid[33] = {0};
    u8 ssid_len = 0;
    u8 ch = 0;
    u8 rsn[MLME_RSN_MAX];
    u8 rsn_len = 0;
    u8 dtim = 0;
    u16 bcn_int = (u16)(p[32] | (p[33] << 8));
    u16 capab = (u16)(p[34] | (p[35] << 8));

    while (ie + 2 <= end) {
        u8 id = ie[0], elen = ie[1];
        if (ie + 2 + elen > end)
            break;
        if (id == 0 && elen <= 32) {
            memcpy(ssid, ie + 2, elen);
            ssid_len = elen;
        } else if (id == 3 && elen >= 1) {
            ch = ie[2];
        } else if (id == 5 && elen >= 1) {
            dtim = ie[2];
        } else if (id == 48 && elen <= MLME_RSN_MAX) {
            memcpy(rsn, ie + 2, elen);
            rsn_len = elen;
        }
        ie += 2 + elen;
    }

    if (probe_resp)
        rtw89_rx_probe_resp++;
    else
        rtw89_rx_beacons++;

    int slot = -1;
    for (int i = 0; i < g_ap_count; i++) {
        if (memcmp(g_aps[i].bssid, bssid, 6) == 0) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        if (g_ap_count >= MLME_MAX_AP)
            return;
        slot = g_ap_count++;
        memset(&g_aps[slot], 0, sizeof(g_aps[slot]));
    }

    struct mlme_ap *ap = &g_aps[slot];
    memcpy(ap->bssid, bssid, 6);
    memcpy(rtw89_rx_bssid, bssid, 6);
    ap->ssid_len = ssid_len;
    memcpy(ap->ssid, ssid, ssid_len);
    ap->ssid[ssid_len] = 0;
    memcpy(rtw89_rx_ssid, ap->ssid, 33);
    ap->ch = ch;
    ap->band = ch >= 36 ? RTW89_BAND_5G : RTW89_BAND_2G;
    ap->capab = capab;
    ap->bcn_int = bcn_int;
    ap->dtim = dtim;
    ap->rsn_len = rsn_len;
    if (rsn_len)
        memcpy(ap->rsn, rsn, rsn_len);
    ap->valid = true;

    if (ssid_len && slot == g_ap_count - 1)
        KLOG_INFO("[mlme] found AP %s (%02x:%02x:%02x:%02x:%02x:%02x) ch%u rsn=%u\n", ap->ssid,
                  bssid[0], bssid[1], bssid[2], bssid[3], bssid[4], bssid[5], ch, rsn_len);
}

/* ── WPA2-PSK 4-way（M4）─────────────────────────────────────── */

/* 把一段 EAPOL 帧包进 802.11 Data(ToDS) + LLC/SNAP(0x888e) 发出去 */
static int mlme_send_eapol(const u8 *eapol, size_t elen)
{
    u8 f[32 + MLME_EAPOL_MAX];

    if (!g_mlme_dev || elen > MLME_EAPOL_MAX)
        return -EINVAL;

    f[0] = 0x08; f[1] = 0x01; /* Data, ToDS */
    f[2] = 0; f[3] = 0;
    memcpy(f + 4, rtw89_mlme_bssid, 6);
    memcpy(f + 10, g_mlme_dev->efuse.addr, 6);
    memcpy(f + 16, rtw89_mlme_bssid, 6);
    f[22] = (u8)((g_seq << 4) & 0xff);
    f[23] = (u8)(((g_seq << 4) >> 8) & 0xff);
    g_seq++;
    f[24] = 0xaa; f[25] = 0xaa; f[26] = 0x03;
    f[27] = 0; f[28] = 0; f[29] = 0;
    f[30] = 0x88; f[31] = 0x8e;
    memcpy(f + 32, eapol, elen);

    return mlme_tx_ex(f, 32 + elen, RTW89_CORE_TX_TYPE_DATA, RTW89_TX_QSEL_BE_0);
}

static int mlme_send_msg2(void)
{
    u8 e[4 + 95 + 2 + MLME_RSN_MAX];
    size_t kdlen = g_ap_rsn_len ? (size_t)g_ap_rsn_len + 2 : 0;
    size_t body = 95 + kdlen;
    size_t elen = 4 + body;

    if (elen > sizeof(e))
        return -EINVAL;

    memset(e, 0, elen);
    e[0] = 2; /* EAPOL version */
    e[1] = 3; /* EAPOL-Key */
    mlme_put_be16(e + 2, (u16)body);
    e[4] = 2; /* RSN key descriptor */
    mlme_put_be16(e + 5, 0x010a); /* version 2 | pairwise | MIC */
    mlme_put_be16(e + 7, 16);     /* CCMP TK 长度 */
    mlme_put_be64(e + 9, g_wpa.replay);
    memcpy(e + 17, g_wpa.snonce, 32);
    mlme_put_be16(e + 97, (u16)kdlen);
    if (kdlen) {
        e[99] = 48; /* RSN IE */
        e[100] = g_ap_rsn_len;
        memcpy(e + 101, g_ap_rsn, g_ap_rsn_len);
    }
    rtw89_wpa_mic(g_wpa.ptk, e, elen, e + 81);

    return mlme_send_eapol(e, elen);
}

static int mlme_send_msg4(u64 replay)
{
    u8 e[4 + 95];

    memset(e, 0, sizeof(e));
    e[0] = 2;
    e[1] = 3;
    mlme_put_be16(e + 2, 95);
    e[4] = 2;
    mlme_put_be16(e + 5, 0x030a); /* version 2 | pairwise | MIC | secure */
    mlme_put_be16(e + 7, 16);
    mlme_put_be64(e + 9, replay);
    rtw89_wpa_mic(g_wpa.ptk, e, sizeof(e), e + 81);

    return mlme_send_eapol(e, sizeof(e));
}

/*
   加密数据帧发送：802.11 Data(ToDS,Protected) + 8 字节 CCMP 头 + LLC/SNAP + payload。
   8852B 的 hw_sec_hdr=false，mac80211 路径由 IEEE80211_KEY_FLAG_GENERATE_IV
   要求主机把 CCMP 头（含 PN）插进 skb；这里手工做同样的事，硬件只负责加密。
*/
static int mlme_tx_ccmp(const u8 *da, const u8 *payload, size_t plen)
{
    u8 f[24 + 8 + 1600];
    u64 pn = ++g_wpa.tx_pn;
    u8 *h = f + 24;

    if (plen > 1600)
        return -EINVAL;

    f[0] = 0x08; f[1] = 0x41; /* Data, ToDS, Protected */
    f[2] = 0; f[3] = 0;
    memcpy(f + 4, rtw89_mlme_bssid, 6);          /* addr1: BSSID */
    memcpy(f + 10, g_mlme_dev->efuse.addr, 6);   /* addr2: SA */
    memcpy(f + 16, da, 6);                       /* addr3: DA */
    f[22] = (u8)((g_seq << 4) & 0xff);
    f[23] = (u8)(((g_seq << 4) >> 8) & 0xff);
    g_seq++;

    /* CCMP header：PN5 PN4 0 (ExtIV|keyid) PN3 PN2 PN1 PN0 */
    h[0] = (u8)(pn >> 40);
    h[1] = (u8)(pn >> 32);
    h[2] = 0;
    h[3] = (u8)(0x20 | ((g_wpa.ptk_keyidx & 0x3) << 6));
    h[4] = (u8)(pn >> 24);
    h[5] = (u8)(pn >> 16);
    h[6] = (u8)(pn >> 8);
    h[7] = (u8)pn;

    memcpy(f + 32, payload, plen);
    return mlme_tx_ex_sec(f, 32 + plen, RTW89_CORE_TX_TYPE_DATA, RTW89_TX_QSEL_BE_0, true);
}

/*
   4-way 完成后的加密通路自检：发一个 CCMP 加密的 ARP request
   （问网关 192.168.100.1，源 IP 用 192.168.100.50，避免和有线网卡冲突）。
   AP 解密并转发后，网关的 ARP reply 会加密回来；RX 侧能解出 LLC/0x0806
   就证明 PTK/GTK 装进硬件且双向加解密都通了。
*/
static int __attribute__((unused)) mlme_send_arp_probe(void)
{
    u8 payload[8 + 28];
    u8 *p = payload;

    *p++ = 0xaa; *p++ = 0xaa; *p++ = 0x03;
    *p++ = 0; *p++ = 0; *p++ = 0;
    *p++ = 0x08; *p++ = 0x06; /* ARP */

    p[0] = 0; p[1] = 1;       /* htype ethernet */
    p[2] = 0x08; p[3] = 0;    /* ptype IPv4 */
    p[4] = 6; p[5] = 4;       /* hlen/plen */
    p[6] = 0; p[7] = 1;       /* request */
    memcpy(p + 8, g_mlme_dev->efuse.addr, 6);
    p[14] = 192; p[15] = 168; p[16] = 100; p[17] = 50;
    memset(p + 18, 0, 6);
    p[24] = 192; p[25] = 168; p[26] = 100; p[27] = 1;
    p += 28;

    static const u8 bcast[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    return mlme_tx_ccmp(bcast, payload, (size_t)(p - payload));
}

static u16 mlme_ip_csum(const u8 *p, unsigned int len)
{
    u32 sum = 0;

    for (unsigned int i = 0; i + 1 < len; i += 2)
        sum += (u16)((p[i] << 8) | p[i + 1]);
    if (len & 1)
        sum += (u16)(p[len - 1] << 8);
    while (sum >> 16)
        sum = (sum & 0xffff) + (sum >> 16);
    return (u16)~sum;
}

/*
   DHCP Discover（广播，加密发出）。AP/路由器只要有 DHCP 服务就会回
   Offer；回复是加密单播或加密广播，能解出 LLC/0x0800 + UDP 67→68
   就说明 CCMP 双向都通了。xid 存在 g_dhcp_xid 里便于对 log。
*/
static u32 g_dhcp_xid;

static int __attribute__((unused)) mlme_send_dhcp_discover(void)
{
    u8 pkt[8 + 20 + 8 + 256];
    u8 *llc = pkt;
    u8 *ip = pkt + 8;
    u8 *udp = ip + 20;
    u8 *dhcp = udp + 8;
    unsigned int dhcp_len = 250;
    unsigned int ip_len = 20 + 8 + dhcp_len;
    unsigned int i;

    memset(pkt, 0, sizeof(pkt));
    llc[0] = 0xaa; llc[1] = 0xaa; llc[2] = 0x03;
    llc[6] = 0x08; llc[7] = 0x00; /* IPv4 */

    g_dhcp_xid = get_random_u32() ^ (u32)ktime_get_ns();

    ip[0] = 0x45; ip[1] = 0;
    mlme_put_be16(ip + 2, (u16)ip_len);
    mlme_put_be16(ip + 4, (u16)(g_dhcp_xid >> 16));
    mlme_put_be16(ip + 6, 0);
    ip[8] = 64; ip[9] = 17; /* TTL, UDP */
    /* src 0.0.0.0, dst 255.255.255.255 */
    memset(ip + 12, 0, 4);
    memset(ip + 16, 0xff, 4);
    mlme_put_be16(ip + 10, mlme_ip_csum(ip, 20));

    mlme_put_be16(udp + 0, 68);
    mlme_put_be16(udp + 2, 67);
    mlme_put_be16(udp + 4, (u16)(8 + dhcp_len));
    mlme_put_be16(udp + 6, 0); /* checksum 不填=不校验 */

    dhcp[0] = 1; /* BOOTREQUEST */
    dhcp[1] = 1; /* ethernet */
    dhcp[2] = 6; /* hlen */
    dhcp[3] = 0;
    dhcp[4] = (u8)(g_dhcp_xid >> 24);
    dhcp[5] = (u8)(g_dhcp_xid >> 16);
    dhcp[6] = (u8)(g_dhcp_xid >> 8);
    dhcp[7] = (u8)g_dhcp_xid;
    mlme_put_be16(dhcp + 10, 0x8000); /* broadcast flag */
    memcpy(dhcp + 28, g_mlme_dev->efuse.addr, 6);
    dhcp[236] = 0x63; dhcp[237] = 0x82; dhcp[238] = 0x53; dhcp[239] = 0x63;
    i = 240;
    dhcp[i++] = 53; dhcp[i++] = 1; dhcp[i++] = 1;          /* Discover */
    dhcp[i++] = 55; dhcp[i++] = 3; dhcp[i++] = 1; dhcp[i++] = 3; dhcp[i++] = 6;
    dhcp[i++] = 255;

    static const u8 bcast[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    return mlme_tx_ccmp(bcast, pkt, 8 + ip_len);
}

/* msg3 的 key data：GTK KDE（00:0f:ac / type 1） */
static void mlme_parse_kdes(const u8 *kd, size_t len)
{
    size_t i = 0;

    while (i + 2 <= len) {
        u8 id = kd[i], l = kd[i + 1];
        const u8 *d = kd + i + 2;

        if (i + 2 + l > len)
            break;
        if (id == 0xdd && l >= 6 && d[0] == 0x00 && d[1] == 0x0f && d[2] == 0xac &&
            d[3] == 0x01) {
            g_wpa.gtk_keyidx = (u8)(d[4] & 0x03);
            g_wpa.gtk_len = (u8)(l - 6);
            if (g_wpa.gtk_len > 32)
                g_wpa.gtk_len = 32;
            memcpy(g_wpa.gtk, d + 6, g_wpa.gtk_len);
            KLOG_INFO("[mlme] GTK KDE: idx=%u len=%u\n", g_wpa.gtk_keyidx, g_wpa.gtk_len);
        }
        i += 2 + l;
    }
}

static int mlme_install_key(const char *name, u8 keyidx, const u8 *key, u8 keylen, bool pairwise)
{
    struct ieee80211_key_conf kc;
    int ret;

    memset(&kc, 0, sizeof(kc));
    kc.keyidx = (s8)keyidx;
    kc.keylen = keylen;
    kc.cipher = WLAN_CIPHER_SUITE_CCMP;
    if (pairwise)
        kc.flags |= IEEE80211_KEY_FLAG_PAIRWISE;
    memcpy(kc.key, key, keylen);

    ret = rtw89_cam_sec_key_add(g_mlme_dev, g_vif, NULL, &kc);
    KLOG_INFO("[mlme] install %s key idx=%u len=%u -> %d hw_idx=%u\n", name, keyidx, keylen, ret,
              kc.hw_key_idx);
    if (ret)
        return ret;

    if (pairwise) {
        g_wpa.ptk_keyidx = kc.hw_key_idx;
        g_wpa.ptk_sec_cam_idx = 0;
        if (g_rtwvif && g_rtwvif->addr_cam.sec_entries[kc.hw_key_idx])
            g_wpa.ptk_sec_cam_idx = g_rtwvif->addr_cam.sec_entries[kc.hw_key_idx]->sec_cam_idx;
        g_wpa.ptk_installed = true;
    } else {
        g_wpa.gtk_installed = true;
    }
    return 0;
}

static void mlme_handle_msg1(const u8 *e, unsigned int elen)
{
    u64 replay = mlme_be64(e + 9);
    u16 key_info = mlme_be16(e + 5);
    (void)elen;

    rtw89_eapol_msg1++;

    /* AP 没收到 msg2 会重发 msg1：沿用 SNonce/PTK 直接补发 msg2 */
    if (g_wpa.state >= 2 && replay == g_wpa.replay &&
        memcmp(e + 17, g_wpa.anonce, 32) == 0) {
        int ret = mlme_send_msg2();
        rtw89_eapol_msg2_tx++;
        KLOG_INFO("[mlme] msg1 retry replay=%llu -> msg2 retx %d\n",
                  (unsigned long long)replay, ret);
        return;
    }

    memcpy(g_wpa.anonce, e + 17, 32);
    g_wpa.replay = replay;

    if (!g_wpa.pmk_ready) {
        rtw89_wpa_derive_pmk(rtw89_wpa_ssid, rtw89_wpa_psk, g_wpa.pmk);
        g_wpa.pmk_ready = true;
    }

    /* SNonce：LCG + ktime 混合。MVP 够用；接真随机源后再换。 */
    u64 t = (u64)ktime_get_ns();
    for (int i = 0; i < 8; i++) {
        u32 r = get_random_u32() ^ (u32)t;
        memcpy(g_wpa.snonce + i * 4, &r, 4);
        t = t * 6364136223846793005ULL + 1442695040888963407ULL;
    }

    rtw89_wpa_derive_ptk(g_wpa.pmk, rtw89_mlme_bssid, g_mlme_dev->efuse.addr, g_wpa.anonce,
                         g_wpa.snonce, g_wpa.ptk);
    g_wpa.state = 2;
    rtw89_wpa_state = 2;

    int ret = mlme_send_msg2();
    rtw89_eapol_msg2_tx++;
    KLOG_INFO("[mlme] msg1: key_info=0x%04x replay=%llu -> msg2 tx=%d\n", key_info,
              (unsigned long long)replay, ret);
}

static void mlme_handle_msg3(const u8 *e, unsigned int elen)
{
    u8 tmp[MLME_EAPOL_MAX];
    u8 mic[16];
    u8 plain[128];
    const u8 *kd;
    size_t plen = 0;
    unsigned int kdlen;
    unsigned int pdu;
    u16 key_info = mlme_be16(e + 5);
    u64 replay = mlme_be64(e + 9);
    int ret;

    rtw89_eapol_msg3_rx++;
    if (elen < 99)
        return;

    /*
       RX 路径交给我们的长度含 4 字节 FCS（QoS Null 也是 26+4=30）。
       EAPOL 自己的 length 字段才是真正的 PDU 长度；MIC 只覆盖 PDU，
       不能把 FCS 算进去，否则一定 mismatch。
    */
    pdu = 4u + mlme_be16(e + 2);
    if (pdu > elen)
        pdu = elen;
    if (pdu < 99 || pdu > sizeof(tmp))
        return;
    if (g_wpa.state < 2) {
        KLOG_ERROR("[mlme] msg3 before msg2; ignore\n");
        return;
    }

    memcpy(tmp, e, pdu);
    memset(tmp + 81, 0, 16);
    rtw89_wpa_mic(g_wpa.ptk, tmp, pdu, mic);
    if (memcmp(mic, e + 81, 16) != 0) {
        rtw89_eapol_mic_bad++;
        KLOG_ERROR("[mlme] msg3 MIC mismatch (pdu=%u elen=%u kdlen=%u)\n", pdu, elen,
                   mlme_be16(e + 97));
        return;
    }
    rtw89_eapol_mic_ok++;

    kdlen = mlme_be16(e + 97);
    if (99u + kdlen > pdu)
        return;
    kd = e + 99;
    if (key_info & 0x1000) {
        if (rtw89_wpa_aes_unwrap(g_wpa.ptk + 16, kd, kdlen, plain, &plen) != 0) {
            KLOG_ERROR("[mlme] msg3 key unwrap failed (kdlen=%u)\n", kdlen);
            return;
        }
        kd = plain;
    } else {
        plen = kdlen;
    }
    mlme_parse_kdes(kd, plen);

    if (!g_wpa.ptk_installed)
        mlme_install_key("PTK", 0, g_wpa.ptk + 32, 16, true);
    if (g_wpa.gtk_len && !g_wpa.gtk_installed)
        mlme_install_key("GTK", g_wpa.gtk_keyidx, g_wpa.gtk, g_wpa.gtk_len, false);

    ret = mlme_send_msg4(replay);
    rtw89_eapol_msg4_tx++;
    g_wpa.state = 4;
    rtw89_wpa_state = 4;
    KLOG_INFO("[mlme] msg3: key_info=0x%04x replay=%llu -> msg4 tx=%d\n", key_info,
              (unsigned long long)replay, ret);
}

/* 把 AP→STA 的 802.11 Data 帧解成以太网帧交给 lwIP */
static void mlme_deliver_eth(const u8 *p, unsigned int len, unsigned int llc_off, u16 proto)
{
    const u8 *pay = p + llc_off + 8;
    unsigned int avail;
    unsigned int plen;
    u8 eth[14 + 1514];

    if (len < llc_off + 8 + 4)
        return;

    avail = len - llc_off - 8 - 4; /* 去掉 FCS */
    plen = avail;

    if (proto == 0x0800) {
        if (avail < 20)
            return;
        u16 iplen = mlme_be16(pay + 2);
        if (iplen >= 20 && iplen <= avail)
            plen = iplen;
    } else if (proto == 0x0806) {
        if (avail < 28)
            return;
        plen = 28;
    } else {
        return; /* 只把 IPv4/ARP 交给 lwIP（IPv6 未启用） */
    }

    if (14 + plen > sizeof(eth))
        return;

    memcpy(eth, p + 4, 6);      /* DA = addr1 */
    memcpy(eth + 6, p + 16, 6); /* SA = addr3 */
    eth[12] = (u8)(proto >> 8);
    eth[13] = (u8)proto;
    memcpy(eth + 14, pay, plen);

    if (g_link_rx_cb && g_link_rx_cb(g_link_rx_ctx, eth, 14 + plen) == 0)
        rtw89_rx_to_stack++;
}

/* 数据帧里的 EAPOL：802.11 头 + LLC/SNAP(0x888e) + EAPOL */
static void mlme_rx_data(const u8 *p, unsigned int len)
{
    u16 fc = (u16)(p[0] | (p[1] << 8));
    bool qos = ((fc >> 4) & 0xf) & 0x8;
    unsigned int off = 24 + (qos ? 2 : 0) + ((fc & 0x8000) ? 4 : 0);
    bool to_me = memcmp(p + 4, g_mlme_dev->efuse.addr, 6) == 0;
    bool group = (p[4] & 0x01) != 0;
    bool protected = (fc & 0x4000) != 0;
    unsigned int llc_off = off;
    bool llc;

    rtw89_rx_data_frames++;
    if (to_me)
        rtw89_rx_to_me++;
    if (to_me && (fc & 0x4000)) {
        rtw89_rx_protected++;
        if (rtw89_rx_protected <= 6)
            KLOG_INFO("[mlme] protected#%u: fc=0x%04x len=%u off=%u a1=%02x:%02x:%02x:%02x:%02x:%02x a3=%02x:%02x:%02x:%02x:%02x:%02x first=%02x%02x%02x%02x\n",
                      rtw89_rx_protected, fc, len, off, p[4], p[5], p[6], p[7], p[8], p[9], p[16],
                      p[17], p[18], p[19], p[20], p[21], p[off], p[off + 1], p[off + 2],
                      p[off + 3]);
    }

    if (len < off + 8)
        return;
    llc = p[off] == 0xaa && p[off + 1] == 0xaa && p[off + 2] == 0x03;
    /* 有些硬件解密后仍保留 8 字节 CCMP 头；两种偏移都试 */
    if (!llc && protected && len >= off + 16) {
        llc_off = off + 8;
        llc = p[llc_off] == 0xaa && p[llc_off + 1] == 0xaa && p[llc_off + 2] == 0x03;
    }
    if (!llc) {
        if (to_me && protected) {
            rtw89_rx_llc_bad++;
            if (rtw89_rx_llc_bad <= 4)
                KLOG_INFO("[mlme] protected LLC not found: fc=0x%04x len=%u bytes=%02x%02x%02x%02x %02x%02x%02x%02x\n",
                          fc, len, p[off], p[off + 1], p[off + 2], p[off + 3], p[off + 4],
                          p[off + 5], p[off + 6], p[off + 7]);
        }
        return;
    }

    u16 proto = (u16)((p[llc_off + 6] << 8) | p[llc_off + 7]);
    if (to_me || group) {
        rtw89_rx_llc_ok++;
        if (rtw89_rx_llc_ok <= 10)
            KLOG_INFO("[mlme] rx llc#%u: proto=0x%04x fc=0x%04x len=%u llc_off=%u to_me=%u group=%u\n",
                      rtw89_rx_llc_ok, proto, fc, len, llc_off, to_me ? 1 : 0, group ? 1 : 0);

        const u8 *pay = p + llc_off + 8;
        unsigned int paylen = len - llc_off - 8;
        if (proto == 0x0806) {
            rtw89_rx_arp++;
        }
        if (proto == 0x0806 && paylen >= 28 && rtw89_rx_llc_ok <= 20) {
            KLOG_INFO("[mlme] ARP: op=%u sha=%02x:%02x:%02x:%02x:%02x:%02x spa=%u.%u.%u.%u tpa=%u.%u.%u.%u\n",
                      (pay[6] << 8) | pay[7], pay[8], pay[9], pay[10], pay[11], pay[12], pay[13],
                      pay[14], pay[15], pay[16], pay[17], pay[24], pay[25], pay[26], pay[27]);
        } else if (proto == 0x0800 && paylen >= 20 && rtw89_rx_llc_ok <= 20) {
            unsigned int ihl = (unsigned int)(pay[0] & 0x0f) * 4;
            KLOG_INFO("[mlme] IPv4: %u.%u.%u.%u -> %u.%u.%u.%u proto=%u len=%u\n", pay[12],
                      pay[13], pay[14], pay[15], pay[16], pay[17], pay[18], pay[19], pay[9],
                      (pay[2] << 8) | pay[3]);
            if (pay[9] == 17 && paylen >= ihl + 8) {
                const u8 *u = pay + ihl;
                u16 sport = (u16)((u[0] << 8) | u[1]);
                u16 dport = (u16)((u[2] << 8) | u[3]);

                KLOG_INFO("[mlme] UDP: %u -> %u len=%u\n", sport, dport,
                          (u[4] << 8) | u[5]);
                if ((sport == 67 || sport == 68) && paylen >= ihl + 8 + 240)
                    KLOG_INFO("[mlme] DHCP: xid=0x%08x\n",
                              (unsigned int)((u[8 + 4] << 24) | (u[8 + 5] << 16) |
                                             (u[8 + 6] << 8) | u[8 + 7]));
            }
        }

        /*
           AP→STA 的数据帧（FromDS=1, ToDS=0, addr2=BSSID）解成以太网帧
           交给 lwIP；其它 BSS 的帧、我们自己的 TX 回环都过滤掉。
        */
        bool from_ds = (fc & 0x0200) != 0;
        bool tods = (fc & 0x0100) != 0;
        if (from_ds && !tods && memcmp(p + 10, rtw89_mlme_bssid, 6) == 0 &&
            proto != 0x888e)
            mlme_deliver_eth(p, len, llc_off, proto);
    }
    if (proto != 0x888e)
        return;

    const u8 *e = p + llc_off + 8;
    unsigned int elen = len - llc_off - 8;
    u8 etype = e[1];

    rtw89_eapol_rx++;
    if (rtw89_eapol_rx <= 8) {
        u16 ki = elen >= 7 ? mlme_be16(e + 5) : 0;
        unsigned int pdu = elen >= 4 ? 4u + mlme_be16(e + 2) : 0;
        unsigned int kdl = elen >= 99 ? mlme_be16(e + 97) : 0;
        KLOG_INFO("[mlme] eapol#%u: fc=0x%04x len=%u off=%u etype=%u elen=%u pdu=%u kdlen=%u key_info=0x%04x a1=%02x:%02x:%02x:%02x:%02x:%02x a2=%02x:%02x:%02x:%02x:%02x:%02x\n",
                  rtw89_eapol_rx, fc, len, llc_off, etype, elen, pdu, kdl, ki, p[4], p[5], p[6],
                  p[7], p[8], p[9], p[10], p[11], p[12], p[13], p[14], p[15]);
    }
    if (etype != 3 || elen < 99)
        return;
    /* 只处理 AP 发给"我们"的 EAPOL（信标里也能看到别的 STA 的握手） */
    if (!to_me)
        return;

    u16 key_info = mlme_be16(e + 5);
    bool mic = (key_info & 0x0100) != 0;
    bool ack = (key_info & 0x0080) != 0;
    bool install = (key_info & 0x0040) != 0;

    if (ack && !mic) {
        mlme_handle_msg1(e, elen);
    } else if (ack && mic && install) {
        mlme_handle_msg3(e, elen);
    }
}

void rtw89_mlme_rx_mgmt(const u8 *p, unsigned int len)
{
    if (len < 24)
        return;

    u16 fc = (u16)(p[0] | (p[1] << 8));
    u8 type = (u8)((fc >> 2) & 3);
    u8 subtype = (u8)((fc >> 4) & 0xf);

    rtw89_rx_frames++;
    if (type == 0)
        rtw89_mgmt_rx++;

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
            u16 reason = (u16)(p[24] | (p[25] << 8));
            rtw89_deauth_rx++;
            if (rtw89_deauth_rx <= 4)
                KLOG_WARN("[mlme] %s from %02x:%02x:%02x:%02x:%02x:%02x reason=%u\n",
                          subtype == 12 ? "deauth" : "disassoc", p[10], p[11], p[12], p[13],
                          p[14], p[15], reason);
        }
        break;
    case 11: /* auth */
        if (len >= 30 && memcmp(p + 4, g_mlme_dev->efuse.addr, 6) == 0) {
            u16 alg = (u16)(p[24] | (p[25] << 8));
            u16 trans = (u16)(p[26] | (p[27] << 8));
            u16 status = (u16)(p[28] | (p[29] << 8));
            if (alg == 0 && trans == 2) {
                rtw89_auth_status = status;
                rtw89_auth_rx++;
                if (rtw89_auth_rx <= 10)
                    KLOG_INFO("[mlme] auth rsp#%u: fc=0x%04x retry=%u status=%u\n", rtw89_auth_rx,
                              fc, !!(fc & 0x0800), status);
                if (status == 0)
                    rtw89_auth_ok = 1;
            }
        }
        break;
    case 1: /* assoc response */
        if (len >= 30) {
            u16 status = (u16)(p[26] | (p[27] << 8));
            u16 aid = (u16)(p[28] | (p[29] << 8));
            bool mine = memcmp(p + 4, g_mlme_dev->efuse.addr, 6) == 0;

            rtw89_assoc_rx++;
            if (rtw89_assoc_rx <= 10)
                KLOG_INFO("[mlme] assoc rsp#%u: fc=0x%04x retry=%u status=%u aid=%u mine=%u a1=%02x:%02x:%02x:%02x:%02x:%02x a2=%02x:%02x:%02x:%02x:%02x:%02x\n",
                          rtw89_assoc_rx, fc, !!(fc & 0x0800), status, aid & 0x3fff, mine ? 1 : 0,
                          p[4], p[5], p[6], p[7], p[8], p[9], p[10], p[11], p[12], p[13], p[14],
                          p[15]);
            if (!mine)
                break;

            rtw89_assoc_status = status;
            if (status == 0) {
                rtw89_assoc_ok = 1;
                rtw89_assoc_aid = aid & 0x3fff;
            }
        }
        break;
    default:
        break;
    }
}

static int mlme_send_auth(const u8 *bssid)
{
    u8 f[30];
    u8 *p = f;

    *p++ = 0xb0; *p++ = 0x00; *p++ = 0; *p++ = 0;
    memcpy(p, bssid, 6); p += 6;
    memcpy(p, g_mlme_dev->efuse.addr, 6); p += 6;
    memcpy(p, bssid, 6); p += 6;
    *p++ = (u8)((g_seq << 4) & 0xff);
    *p++ = (u8)((g_seq << 4) >> 8);
    g_seq++;

    *p++ = 0; *p++ = 0; /* alg: open */
    *p++ = 1; *p++ = 0; /* transaction: 1 */
    *p++ = 0; *p++ = 0; /* status */

    return mlme_tx(f, (size_t)(p - f));
}

static int mlme_send_assoc(const struct mlme_ap *ap)
{
    u8 f[160];
    u8 *p = f;

    *p++ = 0x00; *p++ = 0x00; *p++ = 0; *p++ = 0;
    memcpy(p, ap->bssid, 6); p += 6;
    memcpy(p, g_mlme_dev->efuse.addr, 6); p += 6;
    memcpy(p, ap->bssid, 6); p += 6;
    *p++ = (u8)((g_seq << 4) & 0xff);
    *p++ = (u8)((g_seq << 4) >> 8);
    g_seq++;

    /* capab: ESS | ShortPreamble | Privacy(if RSN) */
    u16 capab = (u16)(0x0021 | (ap->rsn_len ? 0x0010 : 0));
    *p++ = (u8)(capab & 0xff); *p++ = (u8)(capab >> 8);
    *p++ = 10; *p++ = 0; /* listen interval */

    *p++ = 0; *p++ = ap->ssid_len; /* SSID */
    memcpy(p, ap->ssid, ap->ssid_len); p += ap->ssid_len;

    *p++ = 1; *p++ = 4;
    *p++ = 0x82; *p++ = 0x84; *p++ = 0x8b; *p++ = 0x96;

    *p++ = 50; *p++ = 8;
    *p++ = 0x0c; *p++ = 0x12; *p++ = 0x18; *p++ = 0x24;
    *p++ = 0x30; *p++ = 0x48; *p++ = 0x60; *p++ = 0x6c;

    if (ap->rsn_len) {
        *p++ = 48; *p++ = ap->rsn_len;
        memcpy(p, ap->rsn, ap->rsn_len); p += ap->rsn_len;
    }

    return mlme_tx(f, (size_t)(p - f));
}

static int mlme_send_deauth(const u8 *bssid)
{
    u8 f[26];
    u8 *p = f;

    *p++ = 0xc0; *p++ = 0x00; *p++ = 0; *p++ = 0;
    memcpy(p, bssid, 6); p += 6;
    memcpy(p, g_mlme_dev->efuse.addr, 6); p += 6;
    memcpy(p, bssid, 6); p += 6;
    *p++ = (u8)((g_seq << 4) & 0xff);
    *p++ = (u8)(((g_seq << 4) >> 8) & 0xff);
    g_seq++;
    *p++ = 3; *p++ = 0; /* reason 3: STA leaving */
    return mlme_tx(f, (size_t)(p - f));
}

/*
   一次完整的 auth + assoc。auth/assoc 都可能偶发丢帧（尤其是刚上电、
   AP 还留着上一次关联状态时），调用方会重试；每次重试用新的
   sequence number。
*/
static int mlme_try_auth_assoc(const struct mlme_ap *ap, int attempt)
{
    u32 rx0, mgmt0;
    int ret;

    rtw89_auth_ok = 0;
    rtw89_assoc_ok = 0;
    rtw89_auth_status = 0xffff;
    rtw89_assoc_status = 0xffff;

    rx0 = rtw89_rx_frames;
    mgmt0 = rtw89_mgmt_rx;
    ret = mlme_send_auth(ap->bssid);
    KLOG_INFO("[mlme] auth tx (attempt %d) -> %d\n", attempt, ret);
    if (ret)
        return ret;

    for (int i = 0; i < 25 && !rtw89_auth_ok; i++)
        mlme_poll(20);
    if (!rtw89_auth_ok) {
        KLOG_WARN("[mlme] auth timeout attempt %d status=0x%x rx=%u mgmt=%u\n", attempt,
                  rtw89_auth_status, rtw89_rx_frames - rx0, rtw89_mgmt_rx - mgmt0);
        return -ETIMEDOUT;
    }

    /* auth response 之后给 AP 的 auth 状态机/本机 H2C 一点时间 */
    mlme_poll(20);
    mlme_poll(20);

    rx0 = rtw89_rx_frames;
    mgmt0 = rtw89_mgmt_rx;
    ret = mlme_send_assoc(ap);
    KLOG_INFO("[mlme] assoc tx (attempt %d) -> %d\n", attempt, ret);
    if (ret)
        return ret;

    /* 750ms：AP 正常几毫秒就回；给重传/调度留余量 */
    for (int i = 0; i < 38 && !rtw89_assoc_ok; i++)
        mlme_poll(20);
    if (!rtw89_assoc_ok) {
        KLOG_WARN("[mlme] assoc timeout attempt %d status=0x%x rx=%u mgmt=%u assoc_rx=%u deauth=%u\n",
                  attempt, rtw89_assoc_status, rtw89_rx_frames - rx0, rtw89_mgmt_rx - mgmt0,
                  rtw89_assoc_rx, rtw89_deauth_rx);
        return -ETIMEDOUT;
    }
    return 0;
}

/*
   建最小 vif：等价于 mac80211 在 scan/auth 之前调 add_interface，
   再让 rtw89_mac_add_vif() 分配 mac_id、使能 port 0、把 SMA 写进地址 CAM。
   这里 net_type 是 NO_LINK（还没关联），auth response 的 ACK 只依赖 SMA。
*/
static int mlme_vif_add(const struct mlme_ap *ap)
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
    rtw89_vif_rc = (u32)ret;
    rtw89_vif_port_cfg = rtw89_read32(rtwdev, rtw89_mac_reg_by_idx(R_AX_PORT_CFG_P0, 0));
    rtw89_vif_cam_ctrl = rtw89_read32(rtwdev, rtw89_mac_reg_by_idx(R_AX_ADDR_CAM_CTRL, 0));
    rtw89_vif_mac_id = rtwvif->mac_id;
    KLOG_INFO("[mlme] vif add: mac_id=%u port=%u rc=%d port_cfg=0x%08x cam_ctrl=0x%08x\n",
              rtwvif->mac_id, rtwvif->port, ret, rtw89_vif_port_cfg, rtw89_vif_cam_ctrl);

    if (ret) {
        g_vif = NULL;
        g_rtwvif = NULL;
        kfree(vif);
        return ret;
    }

    rtw89_vif_ok = 1;
    return 0;
}

/* 关联完成后：port 切 INFRA + AID，重发 join/cam，让固件激活该 mac_id。 */
static int mlme_vif_assoc(u16 aid)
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

    rtw89_vif_port_cfg = rtw89_read32(rtwdev, rtw89_mac_reg_by_idx(R_AX_PORT_CFG_P0, 0));
    rtw89_vif_cam_ctrl = rtw89_read32(rtwdev, rtw89_mac_reg_by_idx(R_AX_ADDR_CAM_CTRL, 0));
    rtw89_vif_assoc_rc = (u32)rc;
    return rc;
}

int rtw89_mlme_connect(void)
{
    struct rtw89_dev *rtwdev = g_mlme_dev;
    struct mlme_ap *ap = NULL;

    if (!rtwdev)
        return -1;

    /* 优先 yeteng-AAA1（实验环境里信号最强的 AP），否则第一个 */
    for (int i = 0; i < g_ap_count; i++) {
        if (g_aps[i].ssid_len && strcmp((char *)g_aps[i].ssid, "yeteng-AAA1") == 0) {
            ap = &g_aps[i];
            break;
        }
    }
    if (!ap) {
        for (int i = 0; i < g_ap_count; i++) {
            if (g_aps[i].ssid_len) {
                ap = &g_aps[i];
                break;
            }
        }
    }
    if (!ap) {
        KLOG_ERROR("[mlme] no AP found\\n");
        return -1;
    }

    KLOG_INFO("[mlme] connecting: ssid=%s bssid=%02x:%02x:%02x:%02x:%02x:%02x ch=%u rsn=%u\n",
              ap->ssid, ap->bssid[0], ap->bssid[1], ap->bssid[2], ap->bssid[3], ap->bssid[4],
              ap->bssid[5], ap->ch, ap->rsn_len);

    memcpy(rtw89_mlme_bssid, ap->bssid, 6);
    memcpy(rtw89_mlme_ssid, ap->ssid, 33);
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
        u64 t0 = (u64)ktime_get_ns();
        rtw89_wpa_derive_pmk(rtw89_wpa_ssid, rtw89_wpa_psk, g_wpa.pmk);
        g_wpa.pmk_ready = true;
        KLOG_INFO("[mlme] PMK derived in %llu us\n",
                  (unsigned long long)(((u64)ktime_get_ns() - t0) / 1000));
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

    KLOG_INFO("[mlme] associated: ssid=%s aid=%u\n", ap->ssid, rtw89_assoc_aid);

    int aret = mlme_vif_assoc((u16)rtw89_assoc_aid);
    if (aret)
        KLOG_ERROR("[mlme] vif assoc update failed: %d\n", aret);

    int es = mlme_send_eapol_start(ap->bssid);
    KLOG_INFO("[mlme] EAPOL-Start sent (%d)\n", es);

    /* 没有中断：关联后主动轮询 5s，等 AP 的 EAPOL msg1 */
    for (int i = 0; i < 250; i++)
        mlme_poll(20);
    KLOG_INFO("[mlme] 4-way: state=%u msg1=%u msg2_tx=%u msg3_rx=%u mic_ok=%u mic_bad=%u msg4_tx=%u\n",
              rtw89_wpa_state, rtw89_eapol_msg1, rtw89_eapol_msg2_tx, rtw89_eapol_msg3_rx,
              rtw89_eapol_mic_ok, rtw89_eapol_mic_bad, rtw89_eapol_msg4_tx);

    /*
       数据面交给 netif：net_init() 在 probe 之后注册 wifi_link RX
       callback；DHCP/ARP/ping 由网络栈走 wl0。这里不再做 ARP/DHCP 自检。
    */
    return 0;
}

/* ── 给 net/lwip_port/netif_wifi.c 的数据面接口 ───────────────── */

int rtw89_mlme_get_mac(u8 mac[6])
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

int rtw89_mlme_send_eth(const u8 *eth, size_t len)
{
    u8 payload[8 + 1514];
    size_t plen;

    if (!rtw89_mlme_linked())
        return -1;
    if (!eth || len < 14 || len > 1514)
        return -1;

    plen = len - 14;
    payload[0] = 0xaa; payload[1] = 0xaa; payload[2] = 0x03;
    payload[3] = 0; payload[4] = 0; payload[5] = 0;
    payload[6] = eth[12]; /* ethertype */
    payload[7] = eth[13];
    memcpy(payload + 8, eth + 14, plen);

    /* ToDS：addr3 = 以太网目的地址，addr1 = BSSID（见 mlme_tx_ccmp） */
    int ret = mlme_tx_ccmp(eth, payload, 8 + plen);

    if (ret) {
        rtw89_tx_eth_err++;
        if (ret == -ENOMEM)
            rtw89_tx_eth_enomem++;
        else if (ret == -ENOSPC)
            rtw89_tx_eth_enospc++;
        else
            rtw89_tx_eth_eother++;
        if (rtw89_tx_eth_err <= 32)
            KLOG_WARN("[mlme] tx eth ERR %d type=0x%04x len=%u\n", ret,
                      (eth[12] << 8) | eth[13], (unsigned)len);
    } else {
        rtw89_tx_eth_ok++;
        if (rtw89_tx_eth_ok <= 8)
            KLOG_INFO("[mlme] tx eth #%u type=0x%04x len=%u dst=%02x:%02x:%02x:%02x:%02x:%02x\n",
                      rtw89_tx_eth_ok, (eth[12] << 8) | eth[13], (unsigned)len, eth[0], eth[1],
                      eth[2], eth[3], eth[4], eth[5]);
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
        rtwdev->hci.ops->napi_poll(&rtwdev->napi, 64);
}


/* ── 数据面窄接口（给 net/lwip_port/netif_wifi.c；不暴露 lwIP） ── */

int wifi_link_register_rx(wifi_link_rx_cb_t cb, void *ctx)
{
    g_link_rx_cb = cb;
    g_link_rx_ctx = ctx;
    return 0;
}

int wifi_link_get_mac(uint8_t mac[6])
{
    return rtw89_mlme_get_mac(mac);
}

int wifi_link_is_up(void)
{
    return rtw89_mlme_linked();
}

int wifi_link_send_eth(const uint8_t *frame, size_t len)
{
    return rtw89_mlme_send_eth(frame, len);
}

void wifi_link_poll(void)
{
    rtw89_mlme_poll_once();
}

void wifi_link_get_stats(struct wifi_link_stats *out)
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
