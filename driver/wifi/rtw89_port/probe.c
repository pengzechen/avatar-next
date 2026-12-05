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
void rtw89_chan_create(struct rtw89_chan *chan, u8 center_chan, u8 primary_chan,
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

u32 rtw89_port_chip_id;
u8 rtw89_port_cv;
u8 rtw89_port_efuse_valid;

void rtw89_port_rx_probe(void)
{
    static const u8 chans[] = {1, 6, 11, 36, 149};
    static struct ieee80211_channel rx_chan;
    static struct cfg80211_chan_def rx_chandef;
    struct rtw89_pci *rtwpci = (struct rtw89_pci *)g_rtwdev->priv;

    if (!g_rtwdev || !g_rtwdev->chip || !g_rtwdev->chip->ops)
        return;

    extern u32 rtw89_rx_frames;
    extern u32 rtw89_rx_beacons;

    /*
       默认 filter 带 B_AX_A_BCN_CHK_EN，未关联时会把 beacon 按 A1/BSSID
       校验后丢掉。扫描/收 beacon 先清掉它，并打开 sniffer 模式。
    */
    {
        u32 fltr = g_rtwdev->hal.rx_fltr & ~B_AX_A_BCN_CHK_EN;
        fltr |= B_AX_SNIFFER_MODE;
        g_rtwdev->hal.rx_fltr = fltr;
        rtw89_write32(g_rtwdev, R_AX_RX_FLTR_OPT, fltr);
        KLOG_INFO("[rtw89] rx filter=0x%08x (bcn_chk off, sniffer on)\n", fltr);
    }

    /* 先看一眼 RX 环和 PCIe RXHCI 使能状态 */
    if (rtwpci && rtwpci->rx_rings[0].bd_ring.addr.idx) {
        u32 idx = rtw89_read32(g_rtwdev, rtwpci->rx_rings[0].bd_ring.addr.idx);
        u32 cfg1 = rtw89_read32(g_rtwdev, R_AX_PCIE_INIT_CFG1);
        KLOG_INFO("[rtw89] rx ring0 idx=0x%08x len=%u; cfg1=0x%08x rxhci=%u txhci=%u\n", idx,
                  rtwpci->rx_rings[0].bd_ring.len, cfg1, !!(cfg1 & B_AX_RXHCI_EN),
                  !!(cfg1 & B_AX_TXHCI_EN));
    }

    for (unsigned c = 0; c < sizeof(chans) / sizeof(chans[0]); c++) {
        u8 ch = chans[c];
        enum rtw89_band band = ch >= 36 ? RTW89_BAND_5G : RTW89_BAND_2G;
        struct rtw89_chan chan;
        u32 before = rtw89_rx_beacons;

        rtw89_chan_create(&chan, ch, ch, band, RTW89_CHANNEL_WIDTH_20);

        /*
           rtw89_core_update_rx_status() 会解引用 chandef->chan；
           只设置 hal.sub[].chan 不够，chandef 也必须配置，否则收包时
           在 chandef->chan->center_freq 处空指针。
        */
        rx_chan.center_freq = (int)chan.freq;
        rx_chan.band = (band == RTW89_BAND_5G) ? NL80211_BAND_5GHZ : NL80211_BAND_2GHZ;
        rx_chandef.chan = &rx_chan;
        rx_chandef.width = NL80211_CHAN_WIDTH_20_NOHT;
        rx_chandef.center_freq1 = chan.freq;
        rtw89_config_entity_chandef(g_rtwdev, RTW89_SUB_ENTITY_0, &rx_chandef);

        bool band_changed = rtw89_assign_entity_chan(g_rtwdev, RTW89_SUB_ENTITY_0, &chan);
        if (g_rtwdev->chip->ops->set_channel)
            g_rtwdev->chip->ops->set_channel(g_rtwdev, &chan, RTW89_MAC_0, RTW89_PHY_0);
        /* set_channel 只写 MAC/BB/RF 寄存器；RX 需要 RFK（IQK/DCK/TSSI）才不聋 */
        if (band_changed)
            rtw89_chip_rfk_band_changed(g_rtwdev, RTW89_PHY_0);
        rtw89_chip_rfk_channel(g_rtwdev);

        for (int i = 0; i < 15; i++) {
            if (g_rtwdev->hci.ops && g_rtwdev->hci.ops->napi_poll)
                g_rtwdev->hci.ops->napi_poll(&g_rtwdev->napi, 64);
            msleep(20);
        }

        KLOG_INFO("[rtw89] ch%u: +%u beacons (total %u), frames=%u\n", ch,
                  rtw89_rx_beacons - before, rtw89_rx_beacons, rtw89_rx_frames);
    }

    KLOG_INFO("[rtw89] rx scan done: frames=%u beacons=%u\n", rtw89_rx_frames, rtw89_rx_beacons);

    /* 诊断：扫描后 RXQ 的硬件索引有没有前进、描述符里是什么 */
    if (rtwpci) {
        struct rtw89_pci_rx_ring *rx = &rtwpci->rx_rings[RTW89_RXCH_RXQ];
        u32 idx = rtw89_read32(g_rtwdev, rx->bd_ring.addr.idx);
        KLOG_INFO("[rtw89] rxq idx after=0x%08x wp=%u rp=%u len=%u dma=0x%llx\n", idx,
                  rx->bd_ring.wp, rx->bd_ring.rp, rx->bd_ring.len,
                  (unsigned long long)rx->bd_ring.dma);
        if (rx->bd_ring.head) {
            u8 *bd = (u8 *)rx->bd_ring.head;
            KLOG_INFO("[rtw89] bd0=%02x %02x %02x %02x %02x %02x %02x %02x\n", bd[0], bd[1], bd[2],
                      bd[3], bd[4], bd[5], bd[6], bd[7]);
        }
    }
}

int rtw89_port_probe(uintptr_t cfg_va, uintptr_t bar2_va)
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
        rtw89_port_chip_id = g_rtwdev->chip ? (u32)g_rtwdev->chip->chip_id : 0;
        rtw89_port_cv = g_rtwdev->hal.cv;
        rtw89_port_efuse_valid = g_rtwdev->efuse.valid ? 1U : 0U;
        KLOG_INFO("[rtw89] probe state: rc=%d chip_id=0x%x cv=%u efuse=%u\n", g_probe_rc, rtw89_port_chip_id,
                  rtw89_port_cv, rtw89_port_efuse_valid);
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
        rtw89_port_chip_id = g_rtwdev->chip ? (u32)g_rtwdev->chip->chip_id : 0;
        rtw89_port_cv = g_rtwdev->hal.cv;
        rtw89_port_efuse_valid = g_rtwdev->efuse.valid ? 1U : 0U;
        KLOG_INFO("[rtw89] pci_probe ok: chip_id=0x%x cv=%u efuse_valid=%u\n", rtw89_port_chip_id,
                  rtw89_port_cv, rtw89_port_efuse_valid);
    }

    /* M2：FWDL 之后的 MAC/BB/RF 初始化 + HCI start */
    if (g_rtwdev) {
        g_start_rc = rtw89_core_start(g_rtwdev);
        if (g_start_rc)
            KLOG_ERROR("[rtw89] core_start failed: %d\n", g_start_rc);
        else
            KLOG_INFO("[rtw89] core_start ok (MAC/BB/RF up)\n");
    }

    /* M2b：调到 channel 6，轮询 RX 环，看有没有 beacon */
    if (g_rtwdev && g_start_rc == 0)
        rtw89_port_rx_probe();

    return 0;
}

bool rtw89_port_ok(void)
{
    return g_probe_rc == 0;
}

bool rtw89_port_started(void)
{
    return g_start_rc == 0;
}

int rtw89_port_status_dump(char *buf, size_t len)
{
    int cap = (int)len;
    int n = 0;

    n += rt_printf(buf + n, cap - n, "probe: rc=%d chip_id=0x%x cv=%u efuse=%u\n", g_probe_rc,
                   rtw89_port_chip_id, rtw89_port_cv, rtw89_port_efuse_valid);
    n += rt_printf(buf + n, cap - n, "start: rc=%d\n", g_start_rc);
    {
        extern u32 rtw89_rx_frames;
        extern u32 rtw89_rx_beacons;
        extern u8 rtw89_rx_bssid[6];
        extern u8 rtw89_rx_ssid[33];
        n += rt_printf(buf + n, cap - n, "rx: frames=%u beacons=%u bssid=%02x:%02x:%02x:%02x:%02x:%02x ssid=%s\n",
                       rtw89_rx_frames, rtw89_rx_beacons, rtw89_rx_bssid[0], rtw89_rx_bssid[1],
                       rtw89_rx_bssid[2], rtw89_rx_bssid[3], rtw89_rx_bssid[4], rtw89_rx_bssid[5],
                       rtw89_rx_ssid);
    }
    return n;
}
