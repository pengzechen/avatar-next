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
    return n;
}
