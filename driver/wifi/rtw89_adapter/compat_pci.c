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

int pci_alloc_irq_vectors(struct pci_dev *pdev, unsigned int min_vecs, unsigned int max_vecs, unsigned int flags)
{
    (void)pdev;
    (void)min_vecs;
    (void)max_vecs;
    (void)flags;
    return 1;
}

void pci_free_irq_vectors(struct pci_dev *pdev)
{
    /* no-op：IRQ 没有真正申请，见 pci_alloc_irq_vectors()。 */
    (void)pdev;
}

int pci_irq_vector(struct pci_dev *pdev, unsigned int nr)
{
    (void)pdev;
    (void)nr;
    return 0;
}

int devm_request_threaded_irq(struct device *dev, unsigned int irq, void *handler, void *thread_fn,
                              unsigned long irqflags, const char *devname, void *dev_id)
{
    /* no-op：没有注册 handler；返回 0 让上游 probe 继续（IRQ 未接）。 */
    (void)dev;
    (void)irq;
    (void)handler;
    (void)thread_fn;
    (void)irqflags;
    (void)devname;
    (void)dev_id;
    return 0;
}

void devm_free_irq(struct device *dev, unsigned int irq, void *dev_id)
{
    /* no-op：没有真正申请过 IRQ。 */
    (void)dev;
    (void)irq;
    (void)dev_id;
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
