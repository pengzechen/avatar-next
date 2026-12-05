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
    u8 rsn[MLME_RSN_MAX];
    u8 rsn_len;
    bool valid;
};

static struct rtw89_dev *g_mlme_dev;
static struct mlme_ap g_aps[MLME_MAX_AP];
static int g_ap_count;
static u16 g_seq;
static u8 g_ch;

static struct ieee80211_channel g_chan;
static struct cfg80211_chan_def g_chandef;

u32 rtw89_rx_frames;
u32 rtw89_rx_beacons;
u32 rtw89_rx_probe_resp;
u32 rtw89_auth_ok;
u32 rtw89_assoc_ok;
u32 rtw89_auth_status = 0xffff;
u32 rtw89_assoc_status = 0xffff;
u32 rtw89_assoc_aid;
u32 rtw89_eapol_rx;
u32 rtw89_rx_data_frames;
u32 rtw89_eapol_msg1;
u8 rtw89_rx_bssid[6];
u8 rtw89_rx_ssid[33];
u8 rtw89_mlme_bssid[6];
u8 rtw89_mlme_ssid[33];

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

static int mlme_tx_ex(const u8 *buf, size_t len, enum rtw89_core_tx_type type, u8 qsel)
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
    req.desc_info.mac_id = 0;
    req.desc_info.sec_en = false;
    req.desc_info.ch_dma = rtw89_core_get_ch_dma(rtwdev, req.desc_info.qsel);
    req.desc_info.port = 0;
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
    ap->rsn_len = rsn_len;
    if (rsn_len)
        memcpy(ap->rsn, rsn, rsn_len);
    ap->valid = true;

    if (ssid_len && slot == g_ap_count - 1)
        KLOG_INFO("[mlme] found AP %s (%02x:%02x:%02x:%02x:%02x:%02x) ch%u rsn=%u\n", ap->ssid,
                  bssid[0], bssid[1], bssid[2], bssid[3], bssid[4], bssid[5], ch, rsn_len);
}

/* 数据帧里的 EAPOL：802.11 头 + LLC/SNAP(0x888e) + EAPOL */
static void mlme_rx_data(const u8 *p, unsigned int len)
{
    u16 fc = (u16)(p[0] | (p[1] << 8));

    rtw89_rx_data_frames++;
    if (rtw89_rx_data_frames <= 4)
        KLOG_INFO("[mlme] data rx: fc=0x%04x len=%u off24=%02x%02x%02x%02x%02x%02x%02x%02x\n", fc, len,
                  p[24], p[25], p[26], p[27], p[28], p[29], p[30], p[31]);

    bool qos = ((fc >> 4) & 0xf) & 0x8;
    unsigned int off = 24 + (qos ? 2 : 0);

    if (len < off + 8 + 4)
        return;
    if (p[off] != 0xaa || p[off+1] != 0xaa || p[off+2] != 0x03)
        return;
    if (p[off+6] != 0x88 || p[off+7] != 0x8e)
        return;

    const u8 *e = p + off + 8;
    unsigned int elen = len - off - 8;
    u8 etype = e[1];

    rtw89_eapol_rx++;
    if (etype != 3 || elen < 99)
        return;

    u16 key_info = (u16)(e[5] | (e[6] << 8));
    u64 replay = 0;
    for (int i = 0; i < 8; i++)
        replay = (replay << 8) | e[9 + i];

    bool mic = (key_info & 0x0100) != 0;      /* MIC bit */
    bool ack = (key_info & 0x0080) != 0;      /* ACK bit */
    if (ack && !mic)
        rtw89_eapol_msg1++;

    if (rtw89_eapol_msg1 && rtw89_eapol_msg1 <= 1)
        KLOG_INFO("[mlme] EAPOL msg1: key_info=0x%04x replay=%llu anonce=%02x%02x..%02x%02x\n",
                  key_info, (unsigned long long)replay, e[17], e[18], e[45], e[46]);
}

void rtw89_mlme_rx_mgmt(const u8 *p, unsigned int len)
{
    if (len < 24)
        return;

    u16 fc = (u16)(p[0] | (p[1] << 8));
    u8 type = (u8)((fc >> 2) & 3);
    u8 subtype = (u8)((fc >> 4) & 0xf);

    rtw89_rx_frames++;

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
    case 11: /* auth */
        if (len >= 30 && memcmp(p + 4, g_mlme_dev->efuse.addr, 6) == 0) {
            u16 alg = (u16)(p[24] | (p[25] << 8));
            u16 trans = (u16)(p[26] | (p[27] << 8));
            u16 status = (u16)(p[28] | (p[29] << 8));
            if (alg == 0 && trans == 2) {
                rtw89_auth_status = status;
                if (status == 0) {
                    rtw89_auth_ok = 1;
                    KLOG_INFO("[mlme] auth response: status=0\n");
                }
            }
        }
        break;
    case 1: /* assoc response */
        if (len >= 30) {
            u16 status = (u16)(p[26] | (p[27] << 8));
            u16 aid = (u16)(p[28] | (p[29] << 8));
            rtw89_assoc_status = status;
            if (status == 0) {
                rtw89_assoc_ok = 1;
                rtw89_assoc_aid = aid & 0x3fff;
                KLOG_INFO("[mlme] assoc response: status=0 aid=%u\n", rtw89_assoc_aid);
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

void rtw89_mlme_service(void)
{
    mlme_poll(20);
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

    int ret = mlme_send_auth(ap->bssid);
    KLOG_INFO("[mlme] auth tx -> %d\\n", ret);
    if (ret)
        return ret;

    for (int i = 0; i < 25 && !rtw89_auth_ok; i++)
        mlme_poll(20);
    if (!rtw89_auth_ok) {
        KLOG_ERROR("[mlme] auth timeout (status=0x%x)\n", rtw89_auth_status);
        return -ETIMEDOUT;
    }

    ret = mlme_send_assoc(ap);
    KLOG_INFO("[mlme] assoc tx -> %d\\n", ret);
    if (ret)
        return ret;

    for (int i = 0; i < 50 && !rtw89_assoc_ok; i++)
        mlme_poll(20);
    if (!rtw89_assoc_ok) {
        KLOG_ERROR("[mlme] assoc timeout (status=0x%x)\n", rtw89_assoc_status);
        return -ETIMEDOUT;
    }

    KLOG_INFO("[mlme] associated: ssid=%s aid=%u\n", ap->ssid, rtw89_assoc_aid);

    int es = mlme_send_eapol_start(ap->bssid);
    KLOG_INFO("[mlme] EAPOL-Start sent (%d)\n", es);

    /* 没有中断：关联后主动轮询 2s，等 AP 的 EAPOL msg1 */
    for (int i = 0; i < 100; i++)
        mlme_poll(20);
    return 0;
}
