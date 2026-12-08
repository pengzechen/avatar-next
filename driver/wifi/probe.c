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
#include "vendor.h"
#include "driver/wifi_station.h"
#include "security/wpa.h"
#include "wifi_log.h"
#include "rtw89_adapter/adapter.h"

/*
   8852BE 的 chip/bus 描述体只在 rtw8852be_info.c 里定义（上游同名文件
   带 module_pci_driver 入口，没有编进来），没有头文件声明。
*/
extern const struct rtw89_driver_info rtw89_8852be_info;

static struct pci_dev g_pdev;
static struct pci_bus g_bus;
static struct pci_device_id g_id;

static int g_probe_rc = -1;
static int g_start_rc = -2;
static bool g_probe_done;
static struct rtw89_dev *g_rtwdev;

/* probe 后缓存的芯片身份，只给 /proc/wifi 的 dump 用。 */
static uint32_t g_chip_id;
static uint8_t g_cv;
static uint8_t g_efuse_valid;
static uint32_t g_wpa_selftest_ok;

static void adapter_capture_identity(struct rtw89_dev *rtwdev)
{
    g_rtwdev = rtwdev;
    if (!rtwdev)
        return;

    g_chip_id = rtwdev->chip ? (uint32_t)rtwdev->chip->chip_id : 0;
    g_cv = rtwdev->hal.cv;
    g_efuse_valid = rtwdev->efuse.valid ? 1U : 0U;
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
    extern int rtl8852be_msi_irq(void);
    g_pdev.irq = rtl8852be_msi_irq() ? rtl8852be_msi_irq() : 241;

    memset(&g_id, 0, sizeof(g_id));
    g_id.vendor = 0x10EC;
    g_id.device = 0xB852;
    g_id.driver_data = (kernel_ulong_t)&rtw89_8852be_info;

    g_probe_rc = rtw89_pci_probe(&g_pdev, &g_id);

    struct ieee80211_hw *hw = (struct ieee80211_hw *)g_pdev.drvdata;
    if (hw && hw->priv) {
        adapter_capture_identity((struct rtw89_dev *)hw->priv);
        KLOG_INFO("[rtw89] probe state: rc=%d chip_id=0x%x cv=%u efuse=%u\n", g_probe_rc, g_chip_id, g_cv,
                  g_efuse_valid);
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

    adapter_capture_identity((struct rtw89_dev *)hw->priv);
    if (g_rtwdev)
        KLOG_INFO("[rtw89] pci_probe ok: chip_id=0x%x cv=%u efuse_valid=%u\n", g_chip_id, g_cv, g_efuse_valid);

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
        char wmsg[160];
        g_wpa_selftest_ok = wifi_wpa_selftest(wmsg, sizeof(wmsg)) ? 1U : 0U;
        KLOG_INFO("[rtw89] %s", wmsg);
        int rc = wifi_station_start(g_rtwdev);
        if (rc)
            KLOG_WARN("[rtw89] wifi_station_start: %d\n", rc);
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

void rtw89_adapter_status_dump(struct wifi_dump *d)
{
    struct wifi_station_stats st;

    /*
       计数器是 u32、无锁：先整体拷一份再格式化，避免同一行里前后取到
       不同时刻的值。
    */
    wifi_station_get_stats(&st);

    wifi_dump_printf(d, "probe: rc=%d chip_id=0x%x cv=%u efuse=%u\n", g_probe_rc, g_chip_id, g_cv, g_efuse_valid);
    extern uint32_t rtw89_pci_irq_count(void);
    extern bool g_ht_enabled;
    extern bool g_ba_established;
    extern uint16_t wifi_station_tx_rate(void);
    extern s8 rtw89_last_rssi_dbm;
    extern uint8_t g_rx_rate_idx, g_rx_encoding, g_rx_bw, g_rx_nss;
    extern int8_t g_rx_signal;
    wifi_dump_printf(d, "start: rc=%d wpa_selftest=%u irq=%u ht=%u ba=%u rate=0x%x rssi=%d rxrate=%u enc=%u bw=%u nss=%u rsig=%d\n", g_start_rc, g_wpa_selftest_ok,
                     rtw89_pci_irq_count(), g_ht_enabled ? 1U : 0U, g_ba_established ? 1U : 0U,
                     wifi_station_tx_rate(), rtw89_last_rssi_dbm, g_rx_rate_idx, g_rx_encoding, g_rx_bw, g_rx_nss, g_rx_signal);
    wifi_dump_printf(d, "eapol: rx=%u msg1=%u data_frames=%u auth_rx=%u assoc_rx=%u\n", st.eapol_rx, st.eapol_msg1,
                     st.rx_data_frames, st.auth_rx, st.assoc_rx);
    wifi_dump_printf(d, "wpa: state=%u msg2_tx=%u msg3_rx=%u msg4_tx=%u mic_ok=%u mic_bad=%u\n", st.wpa_state,
                     st.eapol_msg2_tx, st.eapol_msg3_rx, st.eapol_msg4_tx, st.eapol_mic_ok, st.eapol_mic_bad);
    wifi_dump_printf(d, "data: to_me=%u protected=%u llc_ok=%u llc_bad=%u to_stack=%u\n", st.rx_to_me, st.rx_protected,
                     st.rx_llc_ok, st.rx_llc_bad, st.rx_to_stack);
    wifi_dump_printf(d, "mgmt: rx=%u auth_rx=%u assoc_rx=%u deauth_rx=%u\n", st.rx_mgmt, st.auth_rx, st.assoc_rx,
                     st.deauth_rx);
    wifi_dump_printf(d, "eth: tx_ok=%u tx_err=%u (mem=%u nospc=%u other=%u) rx_arp=%u\n", st.tx_eth_ok, st.tx_eth_err,
                     st.tx_eth_enomem, st.tx_eth_enospc, st.tx_eth_eother, st.rx_arp);
    wifi_dump_printf(d, "vif: ok=%u add_rc=%u assoc_rc=%u mac_id=%u port_cfg=0x%08x cam_ctrl=0x%08x\n", st.vif_ok,
                     st.vif_rc, st.vif_assoc_rc, st.vif_mac_id, st.vif_port_cfg, st.vif_cam_ctrl);
    wifi_dump_printf(d, "mlme: auth=%u assoc=%u aid=%u bssid=%02x:%02x:%02x:%02x:%02x:%02x ssid=%s\n", st.auth_ok,
                     st.assoc_ok, st.assoc_aid, st.bssid[0], st.bssid[1], st.bssid[2], st.bssid[3], st.bssid[4],
                     st.bssid[5], (const char *)st.ssid);
    wifi_dump_printf(d, "rx: frames=%u beacons=%u probe_resp=%u bssid=%02x:%02x:%02x:%02x:%02x:%02x ssid=%s\n",
                     st.rx_frames, st.rx_beacons, st.rx_probe_resp, st.rx_bssid[0], st.rx_bssid[1], st.rx_bssid[2],
                     st.rx_bssid[3], st.rx_bssid[4], st.rx_bssid[5], (const char *)st.rx_ssid);
}
