/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   probe.c — 在 Avatar OS 里调用上游 rtw89_pci_probe()

   把 M0 验证过的 config 窗口 / BAR2 塞进一个 struct pci_dev，然后
   走 8852BE 的 driver_info（从 rtw8852be.c 收编）→ rtw89_pci_probe()。
   成功之后 rtwdev 在 hw->priv，后面就可以调 mac_partial_init()/FWDL。
*/

#include "rtw89_os.h"
#include "core.h"
#include "pci.h"
#include "reg.h"
#include "chan.h"
#include "driver/wifi_station.h"

#include <stdarg.h>

extern int my_vsnprintf(char *buf, int size, const char *fmt, va_list va);

/* my_vsnprintf 收的是 va_list，不能在变参函数里直接当 printf 用 */
static int rt_printf(char *buf, int size, const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = my_vsnprintf(buf, size, fmt, ap);
    va_end(ap);
    return n;
}

extern const struct rtw89_driver_info rtw89_8852be_info;
int rtw89_pci_probe(struct pci_dev *pdev, const struct pci_device_id *id);
int rtw89_mac_partial_init(struct rtw89_dev *rtwdev);
int rtw89_core_start(struct rtw89_dev *rtwdev);
void rtw89_chan_create(struct rtw89_chan *chan, uint8_t center_chan, uint8_t primary_chan,
                       enum rtw89_band band, enum rtw89_bandwidth bandwidth);
bool rtw89_assign_entity_chan(struct rtw89_dev *rtwdev, enum rtw89_sub_entity_idx idx,
                              const struct rtw89_chan *new);

static struct pci_dev g_pdev;
static struct pci_bus g_bus;
static struct pci_device_id g_id;

static int g_probe_rc = -1;
static int g_start_rc = -2;
static bool g_probe_done;
static struct rtw89_dev *g_rtwdev;

uint32_t rtw89_adapter_chip_id;
uint8_t rtw89_adapter_cv;
uint32_t rtw89_wpa_ok;
uint8_t rtw89_adapter_efuse_valid;

int rtw89_mlme_set_channel(uint8_t ch);
int rtw89_mlme_connect(void);
void rtw89_mlme_init(struct rtw89_dev *rtwdev);

void rtw89_adapter_rx_probe(void)
{
    static const uint8_t chans[] = {1, 6, 11, 36, 149};
    struct rtw89_pci *rtwpci = (struct rtw89_pci *)g_rtwdev->priv;

    if (!g_rtwdev || !g_rtwdev->chip || !g_rtwdev->chip->ops)
        return;

    /*
       默认 filter 带 B_AX_A_BCN_CHK_EN，未关联时会把 beacon 按 A1/BSSID
       校验后丢掉。扫描/收 beacon 先清掉它，并打开 sniffer 模式。
    */
    {
        uint32_t fltr = g_rtwdev->hal.rx_fltr & ~(B_AX_A_BCN_CHK_EN | B_AX_A_UC_CAM_MATCH | B_AX_A_BC_CAM_MATCH);
        fltr |= B_AX_SNIFFER_MODE;
        g_rtwdev->hal.rx_fltr = fltr;
        rtw89_write32(g_rtwdev, R_AX_RX_FLTR_OPT, fltr);
        KLOG_INFO("[rtw89] rx filter=0x%08x (bcn_chk off, sniffer on)\n", fltr);
    }

    /* 先看一眼 RX 环和 PCIe RXHCI 使能状态 */
    if (rtwpci && rtwpci->rx_rings[0].bd_ring.addr.idx) {
        uint32_t idx = rtw89_read32(g_rtwdev, rtwpci->rx_rings[0].bd_ring.addr.idx);
        uint32_t cfg1 = rtw89_read32(g_rtwdev, R_AX_PCIE_INIT_CFG1);
        KLOG_INFO("[rtw89] rx ring0 idx=0x%08x len=%u; cfg1=0x%08x rxhci=%u txhci=%u\n", idx,
                  rtwpci->rx_rings[0].bd_ring.len, cfg1, !!(cfg1 & B_AX_RXHCI_EN),
                  !!(cfg1 & B_AX_TXHCI_EN));
    }

    for (unsigned c = 0; c < sizeof(chans) / sizeof(chans[0]); c++) {
        uint8_t ch = chans[c];
        enum rtw89_band band = ch >= 36 ? RTW89_BAND_5G : RTW89_BAND_2G;
        (void)band;
        struct wifi_station_stats st;
        wifi_station_get_stats(&st);
        uint32_t before = st.rx_beacons;
        rtw89_mlme_set_channel(ch);

        for (int i = 0; i < 15; i++) {
            if (g_rtwdev->hci.ops && g_rtwdev->hci.ops->napi_poll)
                g_rtwdev->hci.ops->napi_poll(&g_rtwdev->napi, 64);
            msleep(20);
        }

        wifi_station_get_stats(&st);
        KLOG_INFO("[rtw89] ch%u: +%u beacons (total %u), frames=%u\n", ch,
                  st.rx_beacons - before, st.rx_beacons, st.rx_frames);
    }

    struct wifi_station_stats st;
    wifi_station_get_stats(&st);
    KLOG_INFO("[rtw89] rx scan done: frames=%u beacons=%u\n", st.rx_frames, st.rx_beacons);

    (void)rtw89_mlme_connect();

    /* 诊断：扫描后 RXQ 的硬件索引有没有前进、描述符里是什么 */
    if (rtwpci) {
        struct rtw89_pci_rx_ring *rx = &rtwpci->rx_rings[RTW89_RXCH_RXQ];
        uint32_t idx = rtw89_read32(g_rtwdev, rx->bd_ring.addr.idx);
        KLOG_INFO("[rtw89] rxq idx after=0x%08x wp=%u rp=%u len=%u dma=0x%llx\n", idx,
                  rx->bd_ring.wp, rx->bd_ring.rp, rx->bd_ring.len,
                  (unsigned long long)rx->bd_ring.dma);
        if (rx->bd_ring.head) {
            uint8_t *bd = (uint8_t *)rx->bd_ring.head;
            KLOG_INFO("[rtw89] bd0=%02x %02x %02x %02x %02x %02x %02x %02x\n", bd[0], bd[1], bd[2],
                      bd[3], bd[4], bd[5], bd[6], bd[7]);
        }
    }
}

int rtw89_adapter_probe(uintptr_t cfg_va, uintptr_t bar2_va)
{
    if (g_probe_done)
        return g_probe_rc;

    g_probe_done = true;

    memset(&g_pdev, 0, sizeof(g_pdev));
    g_bus.number = 0x20;
    g_pdev.bus = &g_bus;
    g_pdev.dev.init_name = "wifi0";
    g_pdev.devfn = 0;
    g_pdev.vendor = 0x10EC;
    g_pdev.device = 0xB852;
    g_pdev.cfg_base = cfg_va;
    g_pdev.bar[2] = bar2_va;
    g_pdev.irq = 0;

    memset(&g_id, 0, sizeof(g_id));
    g_id.vendor = 0x10EC;
    g_id.device = 0xB852;
    g_id.driver_data = (kernel_ulong_t)&rtw89_8852be_info;

    g_probe_rc = rtw89_pci_probe(&g_pdev, &g_id);

    struct ieee80211_hw *hw = (struct ieee80211_hw *)g_pdev.drvdata;
    if (hw && hw->priv) {
        g_rtwdev = (struct rtw89_dev *)hw->priv;
        rtw89_adapter_chip_id = g_rtwdev->chip ? (uint32_t)g_rtwdev->chip->chip_id : 0;
        rtw89_adapter_cv = g_rtwdev->hal.cv;
        rtw89_adapter_efuse_valid = g_rtwdev->efuse.valid ? 1U : 0U;
        KLOG_INFO("[rtw89] probe state: rc=%d chip_id=0x%x cv=%u efuse=%u\n", g_probe_rc, rtw89_adapter_chip_id,
                  rtw89_adapter_cv, rtw89_adapter_efuse_valid);
    }

    if (g_probe_rc) {
        KLOG_ERROR("[rtw89] pci_probe failed: %d\n", g_probe_rc);
        return g_probe_rc;
    }

    if (!hw) {
        KLOG_ERROR("[rtw89] pci_probe returned 0 but drvdata is NULL\n");
        g_probe_rc = -1;
        return g_probe_rc;
    }

    g_rtwdev = (struct rtw89_dev *)hw->priv;
    if (g_rtwdev) {
        rtw89_adapter_chip_id = g_rtwdev->chip ? (uint32_t)g_rtwdev->chip->chip_id : 0;
        rtw89_adapter_cv = g_rtwdev->hal.cv;
        rtw89_adapter_efuse_valid = g_rtwdev->efuse.valid ? 1U : 0U;
        KLOG_INFO("[rtw89] pci_probe ok: chip_id=0x%x cv=%u efuse_valid=%u\n", rtw89_adapter_chip_id,
                  rtw89_adapter_cv, rtw89_adapter_efuse_valid);
    }

    /* M2：FWDL 之后的 MAC/BB/RF 初始化 + HCI start */
    if (g_rtwdev) {
        g_start_rc = rtw89_core_start(g_rtwdev);
        if (g_start_rc)
            KLOG_ERROR("[rtw89] core_start failed: %d\n", g_start_rc);
        else
            KLOG_INFO("[rtw89] core_start ok (MAC/BB/RF up)\n");
    }

    /* M2b/M3：扫描 + 自研 auth/assoc */
    if (g_rtwdev && g_start_rc == 0) {
        extern int rtw89_wpa_selftest(char *msg, size_t len);
        char wmsg[160];
        rtw89_wpa_ok = rtw89_wpa_selftest(wmsg, sizeof(wmsg)) ? 1U : 0U;
        KLOG_INFO("[rtw89] %s", wmsg);
        rtw89_mlme_init(g_rtwdev);
        rtw89_adapter_rx_probe();
    }

    return 0;
}

bool rtw89_adapter_ok(void)
{
    return g_probe_rc == 0;
}

bool rtw89_adapter_started(void)
{
    return g_start_rc == 0;
}

int rtw89_adapter_status_dump(char *buf, size_t len)
{
    int cap = (int)len;
    int n = 0;
    struct wifi_station_stats st;

    wifi_station_get_stats(&st);

    n += rt_printf(buf + n, cap - n, "probe: rc=%d chip_id=0x%x cv=%u efuse=%u\n", g_probe_rc,
                   rtw89_adapter_chip_id, rtw89_adapter_cv, rtw89_adapter_efuse_valid);
    n += rt_printf(buf + n, cap - n, "start: rc=%d wpa_selftest=%u\n", g_start_rc, rtw89_wpa_ok);
    n += rt_printf(buf + n, cap - n, "eapol: rx=%u msg1=%u data_frames=%u auth_rx=%u assoc_rx=%u\n",
                   st.eapol_rx, st.eapol_msg1, st.rx_data_frames, st.auth_rx, st.assoc_rx);
    n += rt_printf(buf + n, cap - n,
                   "wpa: state=%u msg2_tx=%u msg3_rx=%u msg4_tx=%u mic_ok=%u mic_bad=%u\n",
                   st.wpa_state, st.eapol_msg2_tx, st.eapol_msg3_rx, st.eapol_msg4_tx,
                   st.eapol_mic_ok, st.eapol_mic_bad);
    n += rt_printf(buf + n, cap - n,
                   "data: to_me=%u protected=%u llc_ok=%u llc_bad=%u to_stack=%u\n", st.rx_to_me,
                   st.rx_protected, st.rx_llc_ok, st.rx_llc_bad, st.rx_to_stack);
    n += rt_printf(buf + n, cap - n, "mgmt: rx=%u auth_rx=%u assoc_rx=%u deauth_rx=%u\n",
                   st.rx_mgmt, st.auth_rx, st.assoc_rx, st.deauth_rx);
    n += rt_printf(buf + n, cap - n,
                   "eth: tx_ok=%u tx_err=%u (mem=%u nospc=%u other=%u) rx_arp=%u\n", st.tx_eth_ok,
                   st.tx_eth_err, st.tx_eth_enomem, st.tx_eth_enospc, st.tx_eth_eother, st.rx_arp);
    n += rt_printf(buf + n, cap - n,
                   "vif: ok=%u add_rc=%u assoc_rc=%u mac_id=%u port_cfg=0x%08x cam_ctrl=0x%08x\n",
                   st.vif_ok, st.vif_rc, st.vif_assoc_rc, st.vif_mac_id, st.vif_port_cfg,
                   st.vif_cam_ctrl);
    n += rt_printf(buf + n, cap - n,
                   "mlme: auth=%u assoc=%u aid=%u bssid=%02x:%02x:%02x:%02x:%02x:%02x ssid=%s\n",
                   st.auth_ok, st.assoc_ok, st.assoc_aid, st.bssid[0], st.bssid[1], st.bssid[2],
                   st.bssid[3], st.bssid[4], st.bssid[5], (const char *)st.ssid);
    n += rt_printf(buf + n, cap - n,
                   "rx: frames=%u beacons=%u probe_resp=%u bssid=%02x:%02x:%02x:%02x:%02x:%02x ssid=%s\n",
                   st.rx_frames, st.rx_beacons, st.rx_probe_resp, st.rx_bssid[0], st.rx_bssid[1],
                   st.rx_bssid[2], st.rx_bssid[3], st.rx_bssid[4], st.rx_bssid[5],
                   (const char *)st.rx_ssid);
    return n;
}
