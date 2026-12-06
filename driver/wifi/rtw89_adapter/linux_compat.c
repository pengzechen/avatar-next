/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   linux_compat.c — rtw89 运行期需要的 Linux 内核服务

   文件按子系统分组：time/random、内存、PCI config、PCI 生命周期、
   PCI BAR/IRQ、DMA、skb、firmware、completion、NAPI/BH、workqueue、
   debugfs。空实现集中标注了“为什么现在可以 no-op”和“什么时候必须补”。

   空实现分三类（与 README 的边角符号审计表一致）：
     1. 语义正确 no-op：没有 softirq/BH、没有 IRQ、没有 resource tree；
     2. 最小实现：completion/vzalloc；
     3. 语义不完整：wait_for_completion_timeout 用 WARN_ONCE 暴露。
*/

#include "rtw89_os.h"
#include "net/mac80211.h"

#include "mmio.h"
#include "mm/mm_vm.h"
#include "cache.h"
#include "driver/time.h"
#include "fs/fs_read.h"
#include "driver/irq.h"

#undef kmalloc
#undef kzalloc
#undef kfree
#undef vmalloc
#undef vfree
#include "mm/kmalloc.h"

#include <stdarg.h>

extern int my_vsnprintf(char *buf, int size, const char *fmt, va_list va);

static int rt_printf(char *buf, int size, const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = my_vsnprintf(buf, size, fmt, ap);
    va_end(ap);
    return n;
}

/* ── ktime / random ───────────────────────────────────────────── */
int64_t ktime_get_ns(void)
{
    return (int64_t)timer_get_ns();
}

static uint32_t g_rand_state = 0x12345678U;

uint32_t get_random_u32(void)
{
    g_rand_state = g_rand_state * 1664525U + 1013904223U;
    return g_rand_state;
}

void get_random_mask_addr(uint8_t *addr, const uint8_t *addr_mask, const uint8_t *mask)
{
    for (int i = 0; i < ETH_ALEN; i++)
        addr[i] = (addr_mask[i] & mask[i]) | (get_random_u32() & ~mask[i]);
}

/* ── 内存/ieee80211 hw 分配 ──────────────────────────────────── */
void *kmemdup(const void *src, size_t len, gfp_t gfp)
{
    (void)gfp;
    void *p = os_kmalloc(len);
    if (p)
        memcpy(p, src, len);
    return p;
}

struct ieee80211_hw *ieee80211_alloc_hw(size_t priv_data_len, const struct ieee80211_ops *ops)
{
    struct ieee80211_hw *hw = os_kzalloc(sizeof(*hw) + priv_data_len);
    if (!hw)
        return NULL;

    hw->ops = (struct ieee80211_ops *)ops;
    hw->priv = (uint8_t *)hw + sizeof(*hw);
    hw->wiphy = os_kzalloc(sizeof(struct wiphy));
    if (!hw->wiphy) {
        os_kfree(hw);
        return NULL;
    }
    return hw;
}

void ieee80211_free_hw(struct ieee80211_hw *hw)
{
    if (!hw)
        return;
    os_kfree(hw->wiphy);
    os_kfree(hw);
}

/* 真实现：rtw89 只用它拿零初始化内存。 */
void *vzalloc(unsigned long size)
{
    return os_kzalloc((size_t)size);
}

/* ── PCI config space（真实实现） ─────────────────────────────── */
int pci_read_config_dword(struct pci_dev *pdev, int where, uint32_t *val)
{
    if (!pdev || !pdev->cfg_base)
        return -ENODEV;
    *val = read32((const volatile void *)(pdev->cfg_base + (where & ~3)));
    return 0;
}

int pci_read_config_byte(struct pci_dev *pdev, int where, uint8_t *val)
{
    uint32_t v;

    if (!pdev || !pdev->cfg_base)
        return -ENODEV;
    v = read32((const volatile void *)(pdev->cfg_base + (where & ~3)));
    *val = (uint8_t)(v >> ((where & 3) * 8));
    return 0;
}

int pci_write_config_byte(struct pci_dev *pdev, int where, uint8_t val)
{
    if (!pdev || !pdev->cfg_base)
        return -ENODEV;
    write8(val, (volatile void *)(pdev->cfg_base + where));
    return 0;
}

int pci_write_config_dword(struct pci_dev *pdev, int where, uint32_t val)
{
    if (!pdev || !pdev->cfg_base)
        return -ENODEV;
    write32(val, (volatile void *)(pdev->cfg_base + (where & ~3)));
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
   PCIe legacy INTx 桥：RK3588 pcie2x1l0 的 legacy 线是 GIC SPI 240。
   上游 rtw89_pci_request_irq() 通过 pci_alloc_irq_vectors() 拿到 240，
   再通过 devm_request_threaded_irq() 把 handler/threadfn 交给这里。
*/
typedef irqreturn_t (*pci_irq_handler_t)(int irq, void *dev);

static pci_irq_handler_t g_pci_handler;
static pci_irq_handler_t g_pci_thread;
static void *g_pci_dev;
static unsigned g_pci_irq = 241;
static volatile uint32_t g_pci_irq_count;
static volatile bool g_pci_irq_pending;

bool rtl8852be_msi_ack(void);
void rtl8852be_msi_enable(void);

uint32_t rtw89_pci_irq_count(void)
{
    return g_pci_irq_count;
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
    /* no-op：IRQ 没有真正申请，见 pci_alloc_irq_vectors()。 */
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
   ── DMA mask ──────────────────────────────────────────────────

   DMA 缓冲固定在 0xED000000 的 32-bit 恒等区，不需要 IOMMU/掩码协商；
   两个 set_mask 只是让上游的 setup_mapping 流程继续。
*/
int dma_set_mask(struct device *dev, uint64_t mask)
{
    (void)dev;
    (void)mask;
    return 0;
}

int dma_set_coherent_mask(struct device *dev, uint64_t mask)
{
    (void)dev;
    (void)mask;
    return 0;
}

/* ── DMA ──────────────────────────────────────────────────────── */
#define RTW_DMA_PA       0xED000000UL
#define RTW_DMA_SZ       0x00800000UL
#define RTW_DMA_ALIGN    64
#define RTW_DMA_FREE_MAX 4096

/*
   恒等 DMA 区（0xED000000，8 MiB）原来只有 bump 分配、没有 free：
   rtw89 的 TX skb 在完成中断里 kfree_skb()，但 DMA 数据永远不归还。
   启动时的 FWDL/H2C + DHCP/ARP 之后可用空间就被吃光，表现为
   mlme_tx_ccmp() 的 alloc_skb() 返回 NULL（-ENOMEM），ping 的 ARP
   发不出去。这里加一个按地址排序、可合并的 free list；kfree_skb()
   会把 skb->dma 归还。
*/
struct rtw_dma_free_blk {
    uint32_t off;
    uint32_t size;
};

static uint32_t g_dma_off;
static struct rtw_dma_free_blk g_dma_free[RTW_DMA_FREE_MAX];
static int g_dma_free_n;
static spinlock_t g_dma_lock = SPINLOCK_INIT;

static void dma_free_add(uint32_t off, uint32_t size)
{
    int i = 0;

    while (i < g_dma_free_n && g_dma_free[i].off < off)
        i++;

    if (i > 0 && g_dma_free[i - 1].off + g_dma_free[i - 1].size == off) {
        g_dma_free[i - 1].size += size;
        if (i < g_dma_free_n && g_dma_free[i - 1].off + g_dma_free[i - 1].size == g_dma_free[i].off) {
            g_dma_free[i - 1].size += g_dma_free[i].size;
            for (int j = i; j < g_dma_free_n - 1; j++)
                g_dma_free[j] = g_dma_free[j + 1];
            g_dma_free_n--;
        }
        return;
    }

    if (i < g_dma_free_n && off + size == g_dma_free[i].off) {
        g_dma_free[i].off = off;
        g_dma_free[i].size += size;
        return;
    }

    if (g_dma_free_n >= RTW_DMA_FREE_MAX)
        return;
    for (int j = g_dma_free_n; j > i; j--)
        g_dma_free[j] = g_dma_free[j - 1];
    g_dma_free[i].off = off;
    g_dma_free[i].size = size;
    g_dma_free_n++;
}

void *dma_alloc_coherent(struct device *dev, size_t size, dma_addr_t *handle, gfp_t gfp)
{
    uint64_t flags;
    uint32_t off = 0;
    bool found = false;

    (void)dev;
    (void)gfp;

    size = ALIGN_UP(size, RTW_DMA_ALIGN);
    if (size == 0 || size > RTW_DMA_SZ)
        return NULL;

    spin_lock_irqsave(&g_dma_lock, flags);
    for (int i = 0; i < g_dma_free_n; i++) {
        if (g_dma_free[i].size >= (uint32_t)size) {
            off = g_dma_free[i].off;
            g_dma_free[i].off += (uint32_t)size;
            g_dma_free[i].size -= (uint32_t)size;
            if (g_dma_free[i].size == 0) {
                for (int j = i; j < g_dma_free_n - 1; j++)
                    g_dma_free[j] = g_dma_free[j + 1];
                g_dma_free_n--;
            }
            found = true;
            break;
        }
    }
    if (!found) {
        if (g_dma_off + size > RTW_DMA_SZ) {
            KLOG_WARN_ONCE("[rtw89] dma exhausted: req=%u used=%u free_blocks=%d\n", (unsigned)size, g_dma_off,
                           g_dma_free_n);
            spin_unlock_irqrestore(&g_dma_lock, flags);
            return NULL;
        }
        off = g_dma_off;
        g_dma_off += (uint32_t)size;
    }
    spin_unlock_irqrestore(&g_dma_lock, flags);

    uint64_t pa = RTW_DMA_PA + off;
    void *va = phys_to_virt(pa);
    memset(va, 0, size);
    if (handle)
        *handle = (dma_addr_t)pa;
    return va;
}

void dma_free_coherent(struct device *dev, size_t size, void *cpu_addr, dma_addr_t dma_handle)
{
    uint64_t flags;
    uint32_t off;

    (void)dev;
    (void)cpu_addr;

    size = ALIGN_UP(size, RTW_DMA_ALIGN);
    if (size == 0 || dma_handle < RTW_DMA_PA)
        return;

    off = (uint32_t)(dma_handle - RTW_DMA_PA);
    if (off >= RTW_DMA_SZ || size > RTW_DMA_SZ - off)
        return;

    spin_lock_irqsave(&g_dma_lock, flags);
    dma_free_add(off, (uint32_t)size);
    spin_unlock_irqrestore(&g_dma_lock, flags);
}

dma_addr_t dma_map_single(struct device *dev, void *ptr, size_t size, enum dma_data_direction dir)
{
    (void)dev;
    if (dir != DMA_FROM_DEVICE)
        clean_dcache_range(ptr, size);
    return (dma_addr_t)virt_to_phys(ptr);
}

void dma_unmap_single(struct device *dev, dma_addr_t addr, size_t size, enum dma_data_direction dir)
{
    (void)dev;
    (void)addr;
    if (dir == DMA_FROM_DEVICE)
        invalidate_dcache_range(phys_to_virt(addr), size);
}

void dma_sync_single_for_cpu(struct device *dev, dma_addr_t addr, size_t size, enum dma_data_direction dir)
{
    (void)dev;
    (void)dir;
    invalidate_dcache_range(phys_to_virt(addr), size);
}

void dma_sync_single_for_device(struct device *dev, dma_addr_t addr, size_t size, enum dma_data_direction dir)
{
    (void)dev;
    (void)dir;
    clean_dcache_range(phys_to_virt(addr), size);
}

/* 恒等映射不会失败；保留符号供上游检查。 */
int dma_mapping_error(struct device *dev, dma_addr_t addr)
{
    (void)dev;
    (void)addr;
    return 0;
}

/* ── skb ──────────────────────────────────────────────────────── */
/*
   skb 数据放在 0xED000000 DMA 区：该区现在是 Normal Non-Cacheable，
   设备能 DMA 读到，CPU 也能做未对齐访问（H2C 头是 2 字节）。
*/
struct sk_buff *alloc_skb(unsigned int size, gfp_t gfp)
{
    (void)gfp;

    struct sk_buff *skb = os_kzalloc(sizeof(*skb));
    if (!skb)
        return NULL;

    dma_addr_t pa = 0;
    uint8_t *data = dma_alloc_coherent(NULL, size, &pa, 0);
    if (!data) {
        os_kfree(skb);
        return NULL;
    }

    skb->head = data;
    skb->data = data;
    skb->tail = data;
    skb->end = data + size;
    skb->len = 0;
    skb->dma = pa;
    skb->dma_size = (uint32_t)ALIGN_UP(size, RTW_DMA_ALIGN);
    return skb;
}

struct sk_buff *dev_alloc_skb(unsigned int size)
{
    struct sk_buff *skb = alloc_skb(size + 64, 0);
    if (skb)
        skb_reserve(skb, 64);
    return skb;
}

void kfree_skb(struct sk_buff *skb)
{
    if (!skb)
        return;
    if (skb->dma_size && skb->head)
        dma_free_coherent(NULL, skb->dma_size, skb->head, skb->dma);
    os_kfree(skb);
}

uint8_t *skb_put(struct sk_buff *skb, unsigned int len)
{
    uint8_t *p = skb->tail;
    skb->tail += len;
    skb->len += len;
    return p;
}

uint8_t *skb_push(struct sk_buff *skb, unsigned int len)
{
    skb->data -= len;
    skb->len += len;
    return skb->data;
}

uint8_t *skb_pull(struct sk_buff *skb, unsigned int len)
{
    skb->data += len;
    skb->len -= len;
    return skb->data;
}

void skb_reserve(struct sk_buff *skb, int len)
{
    skb->data += len;
    skb->tail += len;
}

void skb_put_data(struct sk_buff *skb, const void *data, unsigned int len)
{
    uint8_t *p = skb_put(skb, len);
    memcpy(p, data, len);
}

unsigned int skb_headroom(const struct sk_buff *skb)
{
    return (unsigned int)(skb->data - skb->head);
}

unsigned int skb_tailroom(const struct sk_buff *skb)
{
    return (unsigned int)(skb->end - skb->tail);
}

struct sk_buff *skb_copy(const struct sk_buff *skb, gfp_t gfp)
{
    struct sk_buff *n = alloc_skb((unsigned int)(skb->end - skb->head), gfp);
    if (!n)
        return NULL;
    memcpy(n->head, skb->head, (size_t)(skb->tail - skb->head));
    n->data = n->head + (skb->data - skb->head);
    n->tail = n->head + (skb->tail - skb->head);
    n->len = skb->len;
    return n;
}

void skb_queue_head_init(struct sk_buff_head *list)
{
    list->next = (struct sk_buff *)list;
    list->prev = (struct sk_buff *)list;
    list->qlen = 0;
    spinlock_init(&list->lock);
}

void skb_queue_tail(struct sk_buff_head *list, struct sk_buff *skb)
{
    skb->next = (struct sk_buff *)list;
    skb->prev = list->prev;
    list->prev->next = skb;
    list->prev = skb;
    list->qlen++;
}

struct sk_buff *skb_dequeue(struct sk_buff_head *list)
{
    struct sk_buff *skb = list->next;
    if (skb == (struct sk_buff *)list)
        return NULL;
    skb_unlink(skb, list);
    return skb;
}

void skb_unlink(struct sk_buff *skb, struct sk_buff_head *list)
{
    skb->prev->next = skb->next;
    skb->next->prev = skb->prev;
    skb->next = skb->prev = NULL;
    if (list->qlen)
        list->qlen--;
}

/* ── firmware ─────────────────────────────────────────────────── */
struct module;

static int rt_fw_read(const char *name, void *buf, size_t len, uint64_t off)
{
    char path[160];

    rt_printf(path, sizeof(path), "/lib/firmware/%s", name);
    return fs_read_file_range(path, off, buf, len);
}

static uint64_t rt_fw_size(const char *name)
{
    char path[160];
    uint8_t tmp;
    uint64_t size = 0;

    rt_printf(path, sizeof(path), "/lib/firmware/%s", name);
    (void)fs_read_file_head(path, &tmp, 1, &size);
    return size;
}

int request_firmware_nowait(struct module *module, bool uevent, const char *name, struct device *dev, gfp_t gfp,
                            void *context, void (*cont)(const struct firmware *fw, void *context))
{
    (void)module;
    (void)uevent;
    (void)dev;
    (void)gfp;

    uint64_t size = rt_fw_size(name);
    if (size == 0)
        return -ENOENT;

    struct firmware *fw = os_kzalloc(sizeof(*fw));
    if (!fw)
        return -ENOMEM;

    uint8_t *data = os_kmalloc((size_t)size);
    if (!data) {
        os_kfree(fw);
        return -ENOMEM;
    }

    int n = rt_fw_read(name, data, (size_t)size, 0);
    if (n <= 0) {
        os_kfree(data);
        os_kfree(fw);
        return -EIO;
    }

    fw->size = (size_t)n;
    fw->data = data;
    cont(fw, context);
    return 0;
}

int request_partial_firmware_into_buf(const struct firmware **fw, const char *name, struct device *dev, void *buf,
                                      size_t size, size_t offset)
{
    (void)dev;

    /* Linux 的 partial 版本也会给 *fw 一个可 release 的对象（data 为空） */
    struct firmware *f = os_kzalloc(sizeof(*f));
    if (!f)
        return -ENOMEM;
    f->size = 0;
    f->data = NULL;
    if (fw)
        *fw = f;

    int n = rt_fw_read(name, buf, size, offset);
    return n < 0 ? n : 0;
}

void release_firmware(const struct firmware *fw)
{
    if (!fw)
        return;
    if (fw->data)
        os_kfree((void *)fw->data);
    os_kfree((void *)fw);
}

/*
   ── 空实现总则 ─────────────────────────────────────────────────

   这些符号都被编译进来的上游 .o 引用；删掉会 undefined reference。
   这里按“为什么可以空”分组，详细引用者/风险见 README 的
   “边角符号审计”。热路径（BH/NAPI）不打印；deinit/debug 用
   DEBUG_ONCE；语义不完整用 WARN_ONCE。
*/

/* ── BH：Avatar 没有 softirq/BH，配对调用即可 ───────────────── */
void local_bh_disable(void)
{
    /* Avatar 没有 softirq/BH；配对调用仅占位。 */
}

void local_bh_enable(void)
{
    /* Avatar 没有 softirq/BH；配对调用仅占位。 */
}

/* ── NAPI：RX 由 wifi_data_path_poll() 手动驱动 ─────────────── */
int napi_complete_done(struct napi_struct *n, int work)
{
    (void)n;
    (void)work;
    return 1;
}

void napi_synchronize(const struct napi_struct *n)
{
    (void)n;
    KLOG_DEBUG_ONCE("[rtw89] stub: napi_synchronize (polling mode)\n");
}

void synchronize_irq(unsigned int irq)
{
    (void)irq;
    KLOG_DEBUG_ONCE("[rtw89] stub: synchronize_irq (no IRQ)\n");
}

/* ── completion：最小实现 ───────────────────────────────────── */
void complete_all(struct completion *x)
{
    if (x)
        x->done = 1;
}

/*
   语义不完整：没有等待，直接返回非 0。若正常启动打印这行，说明
   H2C/固件路径真的依赖 completion，需要改成真正的等待/ACK 轮询。
*/
unsigned long wait_for_completion_timeout(struct completion *x, unsigned long timeout)
{
    (void)x;
    (void)timeout;
    KLOG_WARN_ONCE("[rtw89] stub: wait_for_completion_timeout returns success without waiting\n");
    return 1;
}

/* ── workqueue：delayed work 本身没有实现 ───────────────────── */
/*
   rtw89_os.h 的 schedule_delayed_work() 返回 0，从没有 pending work；
   所以返回 false（没取消到任何东西）是当前真实语义。
*/
bool cancel_delayed_work(struct delayed_work *dwork)
{
    (void)dwork;
    KLOG_DEBUG_ONCE("[rtw89] stub: cancel_delayed_work (no delayed work)\n");
    return false;
}

/* ── debugfs / dummy netdev / coredump ──────────────────────── */
int init_dummy_netdev(struct net_device *dev)
{
    (void)dev;
    KLOG_DEBUG_ONCE("[rtw89] stub: init_dummy_netdev\n");
    return 0;
}

void dev_coredumpv(void *dev, void *skb, unsigned long len, unsigned int gfp)
{
    (void)dev;
    (void)skb;
    (void)len;
    (void)gfp;
    KLOG_WARN_ONCE("[rtw89] stub: dev_coredumpv dropped (no coredump backend)\n");
}

int seq_printf(struct seq_file *m, const char *fmt, ...)
{
    (void)m;
    (void)fmt;
    KLOG_DEBUG_ONCE("[rtw89] stub: seq_printf\n");
    return 0;
}

int seq_puts(struct seq_file *m, const char *s)
{
    (void)m;
    (void)s;
    KLOG_DEBUG_ONCE("[rtw89] stub: seq_puts\n");
    return 0;
}
