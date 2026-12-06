/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   eapol.c — WPA2-PSK 4-way 握手、EAPOL 帧、PTK/GTK 安装
*/

#include "station_internal.h"

int mlme_send_eapol_start(const uint8_t *bssid)
{
    uint8_t f[64];
    uint8_t *p = f;
    *p++ = 0x08;
    *p++ = 0x01;
    *p++ = 0;
    *p++ = 0;
    memcpy(p, bssid, 6);
    p += 6;
    memcpy(p, g_mlme_dev->efuse.addr, 6);
    p += 6;
    memcpy(p, bssid, 6);
    p += 6;
    *p++ = (uint8_t)((g_seq << 4) & 0xff);
    *p++ = (uint8_t)((g_seq << 4) >> 8);
    g_seq++;
    *p++ = 0xaa;
    *p++ = 0xaa;
    *p++ = 0x03;
    *p++ = 0;
    *p++ = 0;
    *p++ = 0;
    *p++ = 0x88;
    *p++ = 0x8e;
    *p++ = 2;
    *p++ = 1;
    *p++ = 0;
    *p++ = 0;
    return mlme_tx_ex(f, (size_t)(p - f), RTW89_CORE_TX_TYPE_DATA, RTW89_TX_QSEL_BE_0);
}



/* 把一段 EAPOL 帧包进 802.11 Data(ToDS) + LLC/SNAP(0x888e) 发出去 */
int mlme_send_eapol(const uint8_t *eapol, size_t elen)
{
    uint8_t f[32 + MLME_EAPOL_MAX];

    if (!g_mlme_dev || elen > MLME_EAPOL_MAX)
        return -EINVAL;

    f[0] = 0x08;
    f[1] = 0x01; /* Data, ToDS */
    f[2] = 0;
    f[3] = 0;
    memcpy(f + 4, rtw89_mlme_bssid, 6);
    memcpy(f + 10, g_mlme_dev->efuse.addr, 6);
    memcpy(f + 16, rtw89_mlme_bssid, 6);
    f[22] = (uint8_t)((g_seq << 4) & 0xff);
    f[23] = (uint8_t)(((g_seq << 4) >> 8) & 0xff);
    g_seq++;
    f[24] = 0xaa;
    f[25] = 0xaa;
    f[26] = 0x03;
    f[27] = 0;
    f[28] = 0;
    f[29] = 0;
    f[30] = 0x88;
    f[31] = 0x8e;
    memcpy(f + 32, eapol, elen);

    return mlme_tx_ex(f, 32 + elen, RTW89_CORE_TX_TYPE_DATA, RTW89_TX_QSEL_BE_0);
}

int mlme_send_msg2(void)
{
    uint8_t e[4 + 95 + 2 + MLME_RSN_MAX];
    size_t kdlen = g_ap_rsn_len ? (size_t)g_ap_rsn_len + 2 : 0;
    size_t body = 95 + kdlen;
    size_t elen = 4 + body;

    if (elen > sizeof(e))
        return -EINVAL;

    memset(e, 0, elen);
    e[0] = 2; /* EAPOL version */
    e[1] = 3; /* EAPOL-Key */
    mlme_put_be16(e + 2, (uint16_t)body);
    e[4] = 2;                     /* RSN key descriptor */
    mlme_put_be16(e + 5, 0x010a); /* version 2 | pairwise | MIC */
    mlme_put_be16(e + 7, 16);     /* CCMP TK 长度 */
    mlme_put_be64(e + 9, g_wpa.replay);
    memcpy(e + 17, g_wpa.snonce, 32);
    mlme_put_be16(e + 97, (uint16_t)kdlen);
    if (kdlen) {
        e[99] = 48; /* RSN IE */
        e[100] = g_ap_rsn_len;
        memcpy(e + 101, g_ap_rsn, g_ap_rsn_len);
    }
    wifi_wpa_mic(g_wpa.ptk, e, elen, e + 81);

    return mlme_send_eapol(e, elen);
}

int mlme_send_msg4(uint64_t replay)
{
    uint8_t e[4 + 95];

    memset(e, 0, sizeof(e));
    e[0] = 2;
    e[1] = 3;
    mlme_put_be16(e + 2, 95);
    e[4] = 2;
    mlme_put_be16(e + 5, 0x030a); /* version 2 | pairwise | MIC | secure */
    mlme_put_be16(e + 7, 16);
    mlme_put_be64(e + 9, replay);
    wifi_wpa_mic(g_wpa.ptk, e, sizeof(e), e + 81);

    return mlme_send_eapol(e, sizeof(e));
}

/*
   加密数据帧发送：802.11 Data(ToDS,Protected) + 8 字节 CCMP 头 + LLC/SNAP + payload。
   8852B 的 hw_sec_hdr=false，mac80211 路径由 IEEE80211_KEY_FLAG_GENERATE_IV
   要求主机把 CCMP 头（含 PN）插进 skb；这里手工做同样的事，硬件只负责加密。
*/


/* msg3 的 key data：GTK KDE（00:0f:ac / type 1） */
void mlme_parse_kdes(const uint8_t *kd, size_t len)
{
    size_t i = 0;

    while (i + 2 <= len) {
        uint8_t id = kd[i], l = kd[i + 1];
        const uint8_t *d = kd + i + 2;

        if (i + 2 + l > len)
            break;
        if (id == 0xdd && l >= 6 && d[0] == 0x00 && d[1] == 0x0f && d[2] == 0xac && d[3] == 0x01) {
            g_wpa.gtk_keyidx = (uint8_t)(d[4] & 0x03);
            g_wpa.gtk_len = (uint8_t)(l - 6);
            if (g_wpa.gtk_len > 32)
                g_wpa.gtk_len = 32;
            memcpy(g_wpa.gtk, d + 6, g_wpa.gtk_len);
            KLOG_INFO("[mlme] GTK KDE: idx=%u len=%u\n", g_wpa.gtk_keyidx, g_wpa.gtk_len);
        }
        i += 2 + l;
    }
}

int mlme_install_key(const char *name, uint8_t keyidx, const uint8_t *key, uint8_t keylen, bool pairwise)
{
    struct ieee80211_key_conf kc;
    int ret;

    memset(&kc, 0, sizeof(kc));
    kc.keyidx = (int8_t)keyidx;
    kc.keylen = keylen;
    kc.cipher = WLAN_CIPHER_SUITE_CCMP;
    if (pairwise)
        kc.flags |= IEEE80211_KEY_FLAG_PAIRWISE;
    memcpy(kc.key, key, keylen);

    ret = rtw89_cam_sec_key_add(g_mlme_dev, g_vif, NULL, &kc);
    KLOG_INFO("[mlme] install %s key idx=%u len=%u -> %d hw_idx=%u\n", name, keyidx, keylen, ret, kc.hw_key_idx);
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


void mlme_handle_msg1(const uint8_t *e, unsigned int elen)
{
    uint64_t replay = mlme_be64(e + 9);
    uint16_t key_info = mlme_be16(e + 5);
    (void)elen;

    rtw89_eapol_msg1++;

    /* AP 没收到 msg2 会重发 msg1：沿用 SNonce/PTK 直接补发 msg2 */
    if (g_wpa.state >= 2 && replay == g_wpa.replay && memcmp(e + 17, g_wpa.anonce, 32) == 0) {
        int ret = mlme_send_msg2();
        rtw89_eapol_msg2_tx++;
        KLOG_INFO("[mlme] msg1 retry replay=%llu -> msg2 retx %d\n", (unsigned long long)replay, ret);
        return;
    }

    memcpy(g_wpa.anonce, e + 17, 32);
    g_wpa.replay = replay;

    if (!g_wpa.pmk_ready) {
        wifi_wpa_derive_pmk(rtw89_wpa_ssid, rtw89_wpa_psk, g_wpa.pmk);
        g_wpa.pmk_ready = true;
    }

    /* SNonce：LCG + ktime 混合。MVP 够用；接真随机源后再换。 */
    uint64_t t = (uint64_t)ktime_get_ns();
    for (int i = 0; i < 8; i++) {
        uint32_t r = get_random_u32() ^ (uint32_t)t;
        memcpy(g_wpa.snonce + i * 4, &r, 4);
        t = t * 6364136223846793005ULL + 1442695040888963407ULL;
    }

    wifi_wpa_derive_ptk(g_wpa.pmk, rtw89_mlme_bssid, g_mlme_dev->efuse.addr, g_wpa.anonce, g_wpa.snonce, g_wpa.ptk);
    g_wpa.state = 2;
    rtw89_wpa_state = 2;

    int ret = mlme_send_msg2();
    rtw89_eapol_msg2_tx++;
    KLOG_INFO("[mlme] msg1: key_info=0x%04x replay=%llu -> msg2 tx=%d\n", key_info, (unsigned long long)replay, ret);
}

void mlme_handle_msg3(const uint8_t *e, unsigned int elen)
{
    uint8_t tmp[MLME_EAPOL_MAX];
    uint8_t mic[16];
    uint8_t plain[128];
    const uint8_t *kd;
    size_t plen = 0;
    unsigned int kdlen;
    unsigned int pdu;
    uint16_t key_info = mlme_be16(e + 5);
    uint64_t replay = mlme_be64(e + 9);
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
    wifi_wpa_mic(g_wpa.ptk, tmp, pdu, mic);
    if (memcmp(mic, e + 81, 16) != 0) {
        rtw89_eapol_mic_bad++;
        KLOG_ERROR("[mlme] msg3 MIC mismatch (pdu=%u elen=%u kdlen=%u)\n", pdu, elen, mlme_be16(e + 97));
        return;
    }
    rtw89_eapol_mic_ok++;

    kdlen = mlme_be16(e + 97);
    if (99u + kdlen > pdu)
        return;
    kd = e + 99;
    if (key_info & 0x1000) {
        if (wifi_wpa_aes_unwrap(g_wpa.ptk + 16, kd, kdlen, plain, &plen) != 0) {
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
    KLOG_INFO("[mlme] msg3: key_info=0x%04x replay=%llu -> msg4 tx=%d\n", key_info, (unsigned long long)replay, ret);
}

/* 把 AP→STA 的 802.11 Data 帧解成以太网帧交给 lwIP */
