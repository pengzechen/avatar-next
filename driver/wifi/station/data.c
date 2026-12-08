/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   data.c — 802.11 data <-> Ethernet：CCMP TX、RX LLC 解包、交给网络栈
*/

#include "station_internal.h"


/*
   加密数据帧发送：802.11 Data(ToDS,Protected) + 8 字节 CCMP 头 + LLC/SNAP + payload。
   8852B 的 hw_sec_hdr=false，mac80211 路径由 IEEE80211_KEY_FLAG_GENERATE_IV
   要求主机把 CCMP 头（含 PN）插进 skb；这里手工做同样的事，硬件只负责加密。
*/
int mlme_tx_ccmp(const uint8_t *da, const uint8_t *payload, size_t plen)
{
    uint8_t f[24 + 8 + 1600];
    uint64_t pn = ++g_wpa.tx_pn;
    uint8_t *h;

    if (plen > 1600)
        return -EINVAL;

    /*
       广播/组播不能带 PTK CCMP：DHCP Discover、ARP Request 都是广播，
       之前统一按单播加密，AP 直接丢弃，所以 WiFi 数据面一直起不来。
    */
    if (da[0] & 0x01) {
        /* 广播/组播用 GTK 加密（WPA2 组密钥），keyid 用 gtk_keyidx */
        h = mlme_put_data_hdr_qos(f, 0x41 /* Data, ToDS, Protected */, g_mlme_target.bssid, da);
        h[0] = (uint8_t)(pn >> 40);
        h[1] = (uint8_t)(pn >> 32);
        h[2] = 0;
        h[3] = (uint8_t)(0x20 | ((g_wpa.gtk_keyidx & 0x3) << 6));
        h[4] = (uint8_t)(pn >> 24);
        h[5] = (uint8_t)(pn >> 16);
        h[6] = (uint8_t)(pn >> 8);
        h[7] = (uint8_t)pn;
        memcpy(h + 8, payload, plen);
        g_tx_bmc = 1;
        int ret = mlme_tx_ex_sec(f, 34 + plen, RTW89_CORE_TX_TYPE_DATA, RTW89_TX_QSEL_BE_0, true);
        g_tx_bmc = 0;
        return ret;
    }

    h = mlme_put_data_hdr_qos(f, 0x41 /* Data, ToDS, Protected */, g_mlme_target.bssid, da);

    /* CCMP header：PN5 PN4 0 (ExtIV|keyid) PN3 PN2 PN1 PN0 */
    h[0] = (uint8_t)(pn >> 40);
    h[1] = (uint8_t)(pn >> 32);
    h[2] = 0;
    h[3] = (uint8_t)(0x20 | ((g_wpa.ptk_keyidx & 0x3) << 6));
    h[4] = (uint8_t)(pn >> 24);
    h[5] = (uint8_t)(pn >> 16);
    h[6] = (uint8_t)(pn >> 8);
    h[7] = (uint8_t)pn;

    memcpy(h + 8, payload, plen);
    return mlme_tx_ex_sec(f, 34 + plen, RTW89_CORE_TX_TYPE_DATA, RTW89_TX_QSEL_BE_0, true);
}

/* 把 AP→STA 的 802.11 Data 帧解成以太网帧交给 lwIP */
void mlme_deliver_eth(const uint8_t *p, unsigned int len, unsigned int llc_off, uint16_t proto)
{
    const uint8_t *pay = p + llc_off + 8;
    unsigned int avail;
    unsigned int plen;
    uint8_t eth[14 + 1514];

    if (len < llc_off + 8 + 4)
        return;

    avail = len - llc_off - 8 - 4; /* 去掉 FCS */
    plen = avail;

    if (proto == 0x0800) {
        if (avail < 20)
            return;
        uint16_t iplen = mlme_be16(pay + 2);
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
    eth[12] = (uint8_t)(proto >> 8);
    eth[13] = (uint8_t)proto;
    memcpy(eth + 14, pay, plen);

    if (!g_link_rx_cb) {
        KLOG_WARN_ONCE("[mlme] rx no link cb proto=0x%04x len=%u\n", proto, 14 + plen);
    } else {
        int rc = g_link_rx_cb(g_link_rx_ctx, eth, 14 + plen);
        if (rc == 0)
            g_mlme_stats.rx_to_stack++;
        else
            KLOG_WARN_SAMPLE("[mlme] rx cb err=%d proto=0x%04x len=%u\n", rc, proto, 14 + plen);
    }
}

/* 数据帧里的 EAPOL：802.11 头 + LLC/SNAP(0x888e) + EAPOL */
void mlme_rx_data(const uint8_t *p, unsigned int len)
{
    uint16_t fc = (uint16_t)(p[0] | (p[1] << 8));
    bool qos = ((fc >> 4) & 0xf) & 0x8;
    unsigned int off = 24 + (qos ? 2 : 0) + ((fc & 0x8000) ? 4 : 0);
    bool to_me = memcmp(p + 4, g_mlme_dev->efuse.addr, 6) == 0;
    bool group = (p[4] & 0x01) != 0;
    bool protected = (fc & 0x4000) != 0;
    unsigned int llc_off = off;
    bool llc;

    g_mlme_stats.rx_data_frames++;
    if (to_me)
        g_mlme_stats.rx_to_me++;
    if (to_me && (fc & 0x4000)) {
        g_mlme_stats.rx_protected++;
        if (g_mlme_stats.rx_protected <= 6)
            KLOG_INFO(
                "[mlme] protected#%u: fc=0x%04x len=%u off=%u a1=%02x:%02x:%02x:%02x:%02x:%02x a3=%02x:%02x:%02x:%02x:%02x:%02x first=%02x%02x%02x%02x\n",
                g_mlme_stats.rx_protected, fc, len, off, p[4], p[5], p[6], p[7], p[8], p[9], p[16], p[17], p[18], p[19],
                p[20], p[21], p[off], p[off + 1], p[off + 2], p[off + 3]);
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
            g_mlme_stats.rx_llc_bad++;
            if (g_mlme_stats.rx_llc_bad <= 4)
                KLOG_INFO("[mlme] protected LLC not found: fc=0x%04x len=%u bytes=%02x%02x%02x%02x %02x%02x%02x%02x\n",
                          fc, len, p[off], p[off + 1], p[off + 2], p[off + 3], p[off + 4], p[off + 5], p[off + 6],
                          p[off + 7]);
        }
        return;
    }

    uint16_t proto = (uint16_t)((p[llc_off + 6] << 8) | p[llc_off + 7]);
    if (to_me || group) {
        g_mlme_stats.rx_llc_ok++;
        if (g_mlme_stats.rx_llc_ok <= 10)
            KLOG_INFO("[mlme] rx llc#%u: proto=0x%04x fc=0x%04x len=%u llc_off=%u to_me=%u group=%u\n",
                      g_mlme_stats.rx_llc_ok, proto, fc, len, llc_off, to_me ? 1 : 0, group ? 1 : 0);

        const uint8_t *pay = p + llc_off + 8;
        unsigned int paylen = len - llc_off - 8;
        if (proto == 0x0806) {
            g_mlme_stats.rx_arp++;
        }
        if (proto == 0x0806 && paylen >= 28 && g_mlme_stats.rx_llc_ok <= 20) {
            KLOG_INFO("[mlme] ARP: op=%u sha=%02x:%02x:%02x:%02x:%02x:%02x spa=%u.%u.%u.%u tpa=%u.%u.%u.%u\n",
                      (pay[6] << 8) | pay[7], pay[8], pay[9], pay[10], pay[11], pay[12], pay[13], pay[14], pay[15],
                      pay[16], pay[17], pay[24], pay[25], pay[26], pay[27]);
        } else if (proto == 0x0800 && paylen >= 20 && g_mlme_stats.rx_llc_ok <= 20) {
            unsigned int ihl = (unsigned int)(pay[0] & 0x0f) * 4;
            KLOG_INFO("[mlme] IPv4: %u.%u.%u.%u -> %u.%u.%u.%u proto=%u len=%u\n", pay[12], pay[13], pay[14], pay[15],
                      pay[16], pay[17], pay[18], pay[19], pay[9], (pay[2] << 8) | pay[3]);
            if (pay[9] == 17 && paylen >= ihl + 8) {
                const uint8_t *u = pay + ihl;
                uint16_t sport = (uint16_t)((u[0] << 8) | u[1]);
                uint16_t dport = (uint16_t)((u[2] << 8) | u[3]);

                KLOG_INFO("[mlme] UDP: %u -> %u len=%u\n", sport, dport, (u[4] << 8) | u[5]);
                if ((sport == 67 || sport == 68) && paylen >= ihl + 8 + 240)
                    KLOG_INFO("[mlme] DHCP: xid=0x%08x\n",
                              (unsigned int)((u[8 + 4] << 24) | (u[8 + 5] << 16) | (u[8 + 6] << 8) | u[8 + 7]));
            }
        }

        /*
           AP→STA 的数据帧（FromDS=1, ToDS=0, addr2=BSSID）解成以太网帧
           交给 lwIP；其它 BSS 的帧、我们自己的 TX 回环都过滤掉。
        */
        bool from_ds = (fc & 0x0200) != 0;
        bool tods = (fc & 0x0100) != 0;
        if (from_ds && !tods && memcmp(p + 10, g_mlme_target.bssid, 6) == 0 && proto != 0x888e)
            mlme_deliver_eth(p, len, llc_off, proto);
    }
    if (proto != 0x888e)
        return;

    const uint8_t *e = p + llc_off + 8;
    unsigned int elen = len - llc_off - 8;
    uint8_t etype = e[1];

    g_mlme_stats.eapol_rx++;
    if (g_mlme_stats.eapol_rx <= 8) {
        uint16_t ki = elen >= 7 ? mlme_be16(e + 5) : 0;
        unsigned int pdu = elen >= 4 ? 4u + mlme_be16(e + 2) : 0;
        unsigned int kdl = elen >= 99 ? mlme_be16(e + 97) : 0;
        KLOG_INFO(
            "[mlme] eapol#%u: fc=0x%04x len=%u off=%u etype=%u elen=%u pdu=%u kdlen=%u key_info=0x%04x a1=%02x:%02x:%02x:%02x:%02x:%02x a2=%02x:%02x:%02x:%02x:%02x:%02x\n",
            g_mlme_stats.eapol_rx, fc, len, llc_off, etype, elen, pdu, kdl, ki, p[4], p[5], p[6], p[7], p[8], p[9],
            p[10], p[11], p[12], p[13], p[14], p[15]);
    }
    if (etype != 3 || elen < 99)
        return;
    /* 只处理 AP 发给"我们"的 EAPOL（信标里也能看到别的 STA 的握手） */
    if (!to_me)
        return;

    uint16_t key_info = mlme_be16(e + 5);
    bool mic = (key_info & 0x0100) != 0;
    bool ack = (key_info & 0x0080) != 0;
    bool install = (key_info & 0x0040) != 0;

    if (ack && !mic) {
        mlme_handle_msg1(e, elen);
    } else if (ack && mic && install) {
        mlme_handle_msg3(e, elen);
    }
}

