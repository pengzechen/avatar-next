/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   compat_pci.c — PCI config / 生命周期 / BAR / IRQ 的 shim

   这一组在 Linux 里负责打开 MEM/IO decode、bus master、电源状态和
   BAR 资源；在 Avatar 里由板级 rtl8852be_setup_mmio_bar() 提前做完，
   所以大部分是 no-op（各组上方有为什么可以空的说明）。

   config 窗口的 8/16/32-bit 访问统一走 wifi_pci_cfg.h，和板级驱动共用
   同一份偏移算法。
*/

#include "rtw89_os.h"
#include "wifi_pci_cfg.h"
#include "driver/irq.h"

/* ── PCI config space（真实实现） ─────────────────────────────── */
int pci_read_config_dword(struct pci_dev *pdev, int where, uint32_t *val)
{
    if (!pdev || !pdev->cfg_base)
        return -ENODEV;
    *val = wifi_cfg_read32(pdev->cfg_base, (uint32_t)where);
    return 0;
}

int pci_read_config_byte(struct pci_dev *pdev, int where, uint8_t *val)
{
    if (!pdev || !pdev->cfg_base)
        return -ENODEV;
    *val = wifi_cfg_read8(pdev->cfg_base, (uint32_t)where);
    return 0;
}

int pci_write_config_byte(struct pci_dev *pdev, int where, uint8_t val)
{
    if (!pdev || !pdev->cfg_base)
        return -ENODEV;
    wifi_cfg_write8(pdev->cfg_base, (uint32_t)where, val);
    return 0;
}

int pci_write_config_dword(struct pci_dev *pdev, int where, uint32_t val)
{
    if (!pdev || !pdev->cfg_base)
        return -ENODEV;
    wifi_cfg_write32(pdev->cfg_base, (uint32_t)where, val);
    return 0;
}

/*
   ── PCI 生命周期 ─────────────────────────────────────────────

   这一组在 Linux 里负责打开 MEM/IO decode、bus master、电源状态和
   BAR 资源。当前全部 no-op，原因是板级驱动已经提前做过了：

     rtl8852be_setup_mmio_bar() 先把 BAR2 改到 0xf2200000，然后把
     PCI_COMMAND 置成 MEM_SPACE | BUS_MASTER；之后才进入
     rtw89_pci_probe() -> rtw89_pci_claim_device()。

   另外 Avatar 没有 iomem resource tree，也没有 remove/suspend，所以
   request_regions/release_regions 暂时没有对象可管理。

   未来支持 remove/reprobe/PM 时，这里必须改成真正的
   read-modify-write，并与 rtl8852be_setup_mmio_bar() 合并，避免两处
   各自维护 enable 状态。
*/
int pci_enable_device(struct pci_dev *pdev)
{
    /* no-op：板级 rtl8852be_setup_mmio_bar() 已置 MEM_SPACE|BUS_MASTER。 */
    (void)pdev;
    return 0;
}

void pci_disable_device(struct pci_dev *pdev)
{
    /* no-op：当前没有 remove/suspend，不关板级已打开的解码。 */
    (void)pdev;
}

void pci_set_master(struct pci_dev *pdev)
{
    /* no-op：BUS_MASTER 已由板级驱动置上。 */
    (void)pdev;
}

void pci_clear_master(struct pci_dev *pdev)
{
    /* no-op：只在失败/remove 路径调用，硬件保持 enabled。 */
    (void)pdev;
}

int pci_request_regions(struct pci_dev *pdev, const char *name)
{
    /* no-op：Avatar 没有 iomem resource tree；单设备不会冲突。 */
    (void)pdev;
    (void)name;
    return 0;
}

void pci_release_regions(struct pci_dev *pdev)
{
    /* no-op：和 pci_request_regions() 配对，当前没有资源要释放。 */
    (void)pdev;
}

/*
   ── PCI BAR 映射 / IRQ 资源 ───────────────────────────────────

   pci_iomap() 不现场映射：板级驱动已经把 BAR2 设到 0xf2200000，并把
   虚拟地址存进 pdev->bar[2]，这里直接返回。pci_resource_len() 在
   rtw89_os.h 里返回 0，所以 maxlen 没有意义。

   IRQ 资源整组是占位：当前没有 MSI/MSI-X，也没有 devm_request_irq
   的真正注册；RX 由 net-poll 手动轮询。pci_alloc_irq_vectors() 返回 1
   只是让上游以为“有一个 vector”，不要把它当成中断已经可用。
*/
void *pci_iomap(struct pci_dev *pdev, int bar, unsigned long maxlen)
{
    (void)maxlen;

    if (!pdev || bar < 0 || bar >= 6)
        return NULL;
    return (void *)pdev->bar[bar];
}

void pci_iounmap(struct pci_dev *pdev, void *addr)
{
    /* no-op：BAR 是板级预映射的恒等区，不能在这里 unmap。 */
    (void)pdev;
    (void)addr;
}

int pcie_capability_read_word(struct pci_dev *pdev, int pos, uint16_t *val)
{
    (void)pdev;
    (void)pos;
    if (val)
        *val = 0;
    return 0;
}

int pci_find_ext_capability(struct pci_dev *pdev, int cap)
{
    (void)pdev;
    (void)cap;
    return 0;
}

/*
   ── PCIe MSI/INTx 桥 ──────────────────────────────────────────

   上游 rtw89_pci_request_irq() 通过 pci_alloc_irq_vectors() 拿到一个
   vector，再通过 devm_request_threaded_irq() 交出 handler/threadfn。
   这里把 handler 注册到 Avatar 的 IRQ 框架：

     - LPI（>=8192，GICv3 ITS）由 GIC 分发，pci_irq_bridge 里不再 ack
       设备 MSI（由 ITS 的 pending 表负责）；
     - legacy（<8192）先调用 rtl8852be_msi_ack() 清 DBI 状态。

   重活不在 ISR 里做：只在 bridge 里置 pending，由 net-poll 调用
   rtw89_pci_irq_service() 再执行 threaded handler。
*/
typedef irqreturn_t (*pci_irq_handler_t)(int irq, void *dev);

static pci_irq_handler_t g_pci_handler;
static pci_irq_handler_t g_pci_thread;
static void *g_pci_dev;
static unsigned g_pci_irq = 241;
static volatile uint32_t g_pci_irq_count;
static volatile bool g_pci_irq_pending;
static volatile bool g_wifi_irq_seen;

bool rtl8852be_msi_ack(void);
void rtl8852be_msi_enable(void);
void net_poll_wakeup(void);

uint32_t rtw89_pci_irq_count(void)
{
    return g_pci_irq_count;
}

/* 供 net-poll 做“有中断才 poll”的开关；原子取走，避免漏掉新中断。 */
bool rtw89_pci_irq_take(void)
{
    return __atomic_exchange_n(&g_wifi_irq_seen, false, __ATOMIC_ACQ_REL);
}

/* 由 net-poll 任务上下文调用，避免在 ISR 里执行驱动的 threaded handler。 */
void rtw89_pci_irq_service(void)
{
    if (!g_pci_irq_pending)
        return;
    g_pci_irq_pending = false;
    if (g_pci_thread)
        g_pci_thread((int)g_pci_irq, g_pci_dev);
}

static void pci_irq_bridge(void *frame, void *ctx)
{
    (void)frame;
    (void)ctx;

    __atomic_store_n(&g_wifi_irq_seen, true, __ATOMIC_RELEASE);
    net_poll_wakeup();

    if (g_pci_irq < 8192U && !rtl8852be_msi_ack())
        return;

    g_pci_irq_count++;

    irqreturn_t ret = IRQ_HANDLED;
    if (g_pci_handler)
        ret = g_pci_handler((int)g_pci_irq, g_pci_dev);
    if (ret == IRQ_WAKE_THREAD && g_pci_thread)
        g_pci_irq_pending = true;
}

int pci_alloc_irq_vectors(struct pci_dev *pdev, unsigned int min_vecs, unsigned int max_vecs, unsigned int flags)
{
    (void)min_vecs;
    (void)max_vecs;
    (void)flags;
    if (pdev && pdev->irq == 0)
        pdev->irq = (int)g_pci_irq;
    return 1;
}

void pci_free_irq_vectors(struct pci_dev *pdev)
{
    (void)pdev;
}

int pci_irq_vector(struct pci_dev *pdev, unsigned int nr)
{
    (void)nr;
    return pdev ? pdev->irq : 0;
}

int devm_request_threaded_irq(struct device *dev, unsigned int irq, void *handler, void *thread_fn,
                              unsigned long irqflags, const char *devname, void *dev_id)
{
    (void)dev;
    (void)irqflags;
    (void)devname;

    if (!irq_available() || !handler)
        return 0;

    g_pci_handler = (pci_irq_handler_t)handler;
    g_pci_thread = (pci_irq_handler_t)thread_fn;
    g_pci_dev = dev_id;
    g_pci_irq = irq;

    int rc = irq_register(irq, pci_irq_bridge, NULL);
    if (rc) {
        KLOG_ERROR("[rtw89] irq_register(%u) failed: %d\n", irq, rc);
        return rc;
    }

    if (irq < 8192U) {
        irq_set_priority(irq, 0xA0);
        irq_set_trigger(irq, false); /* DWC msg/MSI line: level high */
        irq_enable(irq, true);
    }
    rtl8852be_msi_enable();
    KLOG_INFO("[rtw89] MSI registered: irq=%u handler=%p thread=%p\n", irq, handler, thread_fn);
    return 0;
}

void devm_free_irq(struct device *dev, unsigned int irq, void *dev_id)
{
    (void)dev;
    (void)dev_id;
    irq_enable(irq, false);
    g_pci_handler = NULL;
    g_pci_thread = NULL;
}

/*
   dev_get_drvdata() 在 rtw89 里只被 PM 的 suspend/resume 调用（两者都是
   __maybe_unused，当前不会被调用）。struct device 是 struct pci_dev 的
   第一个成员，drvdata 存在 pci_dev 上，所以按 container_of 取回 ——
   与 pci_set_drvdata()/pci_get_drvdata() 看到的是同一个字段。
*/
void *dev_get_drvdata(const struct device *dev)
{
    if (!dev)
        return NULL;
    return container_of(dev, struct pci_dev, dev)->drvdata;
}
