/*
   SPDX-License-Identifier: MIT

   netif_wifi.c — 把 rtw89 自研 MLME 的加密数据通路接到 lwIP（wlan0）

   TX：lwIP pbuf → 以太网帧 → wifi_data_path_transmit()（802.11 ToDS + CCMP）
   RX：WiFi core 解出以太网帧 → 注册的 wifi_data_path RX callback → netif->input

   只有 WIFI=rtl8852be 的构建才编译真实内容；其它构建保留空桩，
   net_init()/net_poll_once() 可以无条件调用。
*/

#include "net/wifi_netif.h"
#include "driver/wifi_data_path.h"

#include "klog.h"
#include "string.h"

#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "lwip/etharp.h"
#include "lwip/ip4_addr.h"
#include "lwip/dhcp.h"
#include "netif/ethernet.h"

#if defined(DRIVER_WIFI_RTL8852BE)

static struct netif g_wifi_netif;
static bool g_wifi_added;
static bool g_ip_logged;

static void wifi_log_ip(void)
{
    const ip4_addr_t *ip = netif_ip4_addr(&g_wifi_netif);
    const ip4_addr_t *mask = netif_ip4_netmask(&g_wifi_netif);
    const ip4_addr_t *gw = netif_ip4_gw(&g_wifi_netif);

    if (ip4_addr_isany_val(*ip))
        return;
    KLOG_INFO("[net] wl0 up ip=%u.%u.%u.%u/%u.%u.%u.%u gw=%u.%u.%u.%u\n", ip4_addr1(ip),
              ip4_addr2(ip), ip4_addr3(ip), ip4_addr4(ip), ip4_addr1(mask), ip4_addr2(mask),
              ip4_addr3(mask), ip4_addr4(mask), ip4_addr1(gw), ip4_addr2(gw), ip4_addr3(gw),
              ip4_addr4(gw));
}

static void wifi_status_cb(struct netif *netif)
{
    (void)netif;
    if (g_wifi_added) {
        const ip4_addr_t *ip = netif_ip4_addr(&g_wifi_netif);

        if (!ip4_addr_isany_val(*ip)) {
            netif_set_default(&g_wifi_netif);
            if (!g_ip_logged) {
                g_ip_logged = true;
                KLOG_WARN("[net] wl0 ip=%u.%u.%u.%u/%u.%u.%u.%u default set\n",
                          ip4_addr1(ip), ip4_addr2(ip), ip4_addr3(ip), ip4_addr4(ip),
                          ip4_addr1(netif_ip4_netmask(&g_wifi_netif)),
                          ip4_addr2(netif_ip4_netmask(&g_wifi_netif)),
                          ip4_addr3(netif_ip4_netmask(&g_wifi_netif)),
                          ip4_addr4(netif_ip4_netmask(&g_wifi_netif)));
                wifi_log_ip();
            }
        } else {
            KLOG_WARN_ONCE("[net] wl0 has no IPv4 address\n");
        }
    }
}

static err_t wifi_netif_transmit(struct netif *netif, struct pbuf *p)
{
    uint8_t frame[1514];
    size_t off = 0;

    (void)netif;
    for (struct pbuf *q = p; q != NULL; q = q->next) {
        if (off + q->len > sizeof(frame))
            return ERR_BUF;
        memcpy(frame + off, q->payload, q->len);
        off += q->len;
        if (q->tot_len == q->len)
            break;
    }

    if (wifi_data_path_transmit(frame, off) != 0) {
        KLOG_WARN_ONCE("[net] wl0 tx dropped len=%u (not linked?)\n", (unsigned)off);
        return ERR_IF;
    }
    return ERR_OK;
}

static int wifi_netif_rx(void *ctx, const uint8_t *frame, size_t len)
{
    (void)ctx;
    return wifi_netif_input(frame, len);
}

static err_t wifi_netif_init(struct netif *netif)
{
    uint8_t mac[6];

    if (wifi_data_path_get_mac(mac) != 0)
        return ERR_IF;

    netif->name[0] = 'w';
    netif->name[1] = 'l';
    netif->output = etharp_output;
    netif->linkoutput = wifi_netif_transmit;
    netif->hwaddr_len = 6;
    memcpy(netif->hwaddr, mac, 6);
    netif->mtu = 1500;
    netif->flags = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP | NETIF_FLAG_LINK_UP;
    netif_set_status_callback(netif, wifi_status_cb);

    KLOG_INFO("[net] wl0 mac=%02x:%02x:%02x:%02x:%02x:%02x mtu=%u\n", mac[0], mac[1], mac[2],
              mac[3], mac[4], mac[5], (unsigned)netif->mtu);
    return ERR_OK;
}

int wifi_netif_add(void)
{
    ip4_addr_t ip, mask, gw;
    err_t err;

    if (g_wifi_added)
        return 0;
    if (!wifi_data_path_is_ready()) {
        KLOG_WARN("[net] wl0 skipped: WiFi not associated yet\n");
        return -1;
    }

    wifi_data_path_register_rx(wifi_netif_rx, NULL);

    extern char rtw89_wpa_ssid[33];
    /* 按 SSID 选静态网段（DHCP 拿不到地址） */
    if (strcmp(rtw89_wpa_ssid, "pzcgt6") == 0) {
        IP4_ADDR(&ip, 10, 126, 174, 210);
        IP4_ADDR(&mask, 255, 255, 255, 0);
        IP4_ADDR(&gw, 10, 126, 174, 187);
    } else {
        IP4_ADDR(&ip, 192, 168, 1, 210);
        IP4_ADDR(&mask, 255, 255, 255, 0);
        IP4_ADDR(&gw, 192, 168, 1, 1);
    }

    if (!netif_add(&g_wifi_netif, &ip, &mask, &gw, NULL, wifi_netif_init, ethernet_input)) {
        KLOG_ERROR("[net] wl0 netif_add failed\n");
        return -1;
    }

    g_wifi_added = true;
    netif_set_up(&g_wifi_netif);
    netif_set_link_up(&g_wifi_netif);

    (void)err;
    KLOG_WARN("[net] wl0 static ip for %s\n", rtw89_wpa_ssid);

    return 0;
}

void wifi_netif_poll(void)
{
    wifi_data_path_poll();

    if (g_wifi_added && !g_ip_logged) {
        const ip4_addr_t *ip = netif_ip4_addr(&g_wifi_netif);

        if (!ip4_addr_isany_val(*ip)) {
            netif_set_default(&g_wifi_netif);
            g_ip_logged = true;
            wifi_log_ip();
        }
    }
}

int wifi_netif_input(const uint8_t *frame, size_t len)
{
    struct pbuf *p;
    err_t err;

    if (!g_wifi_added || !netif_is_up(&g_wifi_netif) || len == 0 || len > 0xFFFFu)
        return -1;

    p = pbuf_alloc(PBUF_RAW, (u16_t)len, PBUF_POOL);
    if (!p)
        return -1;

    if (pbuf_take(p, frame, (u16_t)len) != ERR_OK) {
        pbuf_free(p);
        return -1;
    }

    err = g_wifi_netif.input(p, &g_wifi_netif);
    if (err != ERR_OK) {
        pbuf_free(p);
        return -1;
    }
    return 0;
}

int wifi_netif_get_ip(uint8_t ip[4], uint8_t mask[4], uint8_t gw[4])
{
    const ip4_addr_t *a;

    if (!g_wifi_added)
        return -1;

    a = netif_ip4_addr(&g_wifi_netif);
    if (ip4_addr_isany_val(*a))
        return -1;

    memcpy(ip, a, 4);
    memcpy(mask, netif_ip4_netmask(&g_wifi_netif), 4);
    memcpy(gw, netif_ip4_gw(&g_wifi_netif), 4);
    return 0;
}

struct netif *wifi_netif_get(void)
{
    return g_wifi_added ? &g_wifi_netif : NULL;
}

#else /* !DRIVER_WIFI_RTL8852BE */

int wifi_netif_add(void)
{
    return -1;
}

void wifi_netif_poll(void)
{
}

int wifi_netif_input(const uint8_t *frame, size_t len)
{
    (void)frame;
    (void)len;
    return -1;
}

int wifi_netif_get_ip(uint8_t ip[4], uint8_t mask[4], uint8_t gw[4])
{
    (void)ip;
    (void)mask;
    (void)gw;
    return -1;
}

struct netif *wifi_netif_get(void)
{
    return NULL;
}

#endif /* DRIVER_WIFI_RTL8852BE */
