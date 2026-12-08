/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   scan.c — BSS 表、beacon/probe 解析、信道设置
*/

#include "station_internal.h"

int rtw89_mlme_set_channel(uint8_t ch)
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


uint8_t g_scan_ch;

void mlme_note_ap(const uint8_t *p, unsigned int len, bool probe_resp)
{
    if (len < 36)
        return;

    const uint8_t *bssid = p + 16;
    const uint8_t *ie = p + 36;
    const uint8_t *end = p + len;
    uint8_t ssid[33] = { 0 };
    uint8_t ssid_len = 0;
    uint8_t ch = 0;
    uint8_t rsn[MLME_RSN_MAX];
    uint8_t rsn_len = 0;
    uint8_t ht_len = 0;
    uint8_t dtim = 0;
    uint16_t bcn_int = (uint16_t)(p[32] | (p[33] << 8));
    uint16_t capab = (uint16_t)(p[34] | (p[35] << 8));

    while (ie + 2 <= end) {
        uint8_t id = ie[0], elen = ie[1];
        if (ie + 2 + elen > end)
            break;
        if (id == 0 && elen <= 32) {
            memcpy(ssid, ie + 2, elen);
            ssid_len = elen;
        } else if (id == 3 && elen >= 1) {
            ch = ie[2];
        } else if (id == 5 && elen >= 1) {
            dtim = ie[2];
        } else if (id == 45 && elen <= 26) {
            ht_len = elen;
        } else if (id == 48 && elen <= MLME_RSN_MAX) {
            memcpy(rsn, ie + 2, elen);
            rsn_len = elen;
        }
        ie += 2 + elen;
    }

    if (probe_resp)
        g_mlme_stats.rx_probe_resp++;
    else
        g_mlme_stats.rx_beacons++;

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
    memcpy(g_mlme_stats.rx_bssid, bssid, 6);
    ap->ssid_len = ssid_len;
    memcpy(ap->ssid, ssid, ssid_len);
    ap->ssid[ssid_len] = 0;
    memcpy(g_mlme_stats.rx_ssid, ap->ssid, 33);
    if (!ch)
        ch = g_scan_ch; /* hidden/probe response 没带 DS 参数时用扫描信道 */
    ap->ch = ch;
    ap->band = ch >= 36 ? RTW89_BAND_5G : RTW89_BAND_2G;
    ap->capab = capab;
    ap->bcn_int = bcn_int;
    ap->dtim = dtim;
    ap->rsn_len = rsn_len;
    ap->ht_len = ht_len;
    if (rsn_len)
        memcpy(ap->rsn, rsn, rsn_len);
    ap->valid = true;

    if (ssid_len && slot == g_ap_count - 1)
        KLOG_INFO("[mlme] found AP %s (%02x:%02x:%02x:%02x:%02x:%02x) ch%u rsn=%u\n", ap->ssid, bssid[0], bssid[1],
                  bssid[2], bssid[3], bssid[4], bssid[5], ch, rsn_len);
}
