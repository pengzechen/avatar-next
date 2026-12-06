/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   linux_rt.c — rtw89 运行期需要的 Linux 内核服务（第一版）

   实现的是 FWDL 真正会走到的路径：
     - PCI config 读写（走 M0 验证过的 0xf2000000 窗口）
     - DMA 一致性内存（恒等映射区 0xED000000）+ map/unmap + cache 维护
     - skb 分配/操作/队列
     - request_firmware（同步版，从 /lib/firmware 读）
     - ktime / random / napi / bh 这些边角
*/

#include "rtw89_os.h"
#include "net/mac80211.h"

#include "mmio.h"
#include "mm/mm_vm.h"
#include "cache.h"
#include "driver/time.h"
#include "fs/fs_read.h"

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

/* ── PCI config / BAR ─────────────────────────────────────────── */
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

int pci_enable_device(struct pci_dev *pdev) { (void)pdev; return 0; }
void pci_disable_device(struct pci_dev *pdev) { (void)pdev; }
void pci_set_master(struct pci_dev *pdev) { (void)pdev; }
void pci_clear_master(struct pci_dev *pdev) { (void)pdev; }
int pci_request_regions(struct pci_dev *pdev, const char *name) { (void)pdev; (void)name; return 0; }
void pci_release_regions(struct pci_dev *pdev) { (void)pdev; }

void *pci_iomap(struct pci_dev *pdev, int bar, unsigned long maxlen)
{
    (void)maxlen;
    if (!pdev || bar < 0 || bar >= 6)
        return NULL;
    return (void *)pdev->bar[bar];
}

void pci_iounmap(struct pci_dev *pdev, void *addr) { (void)pdev; (void)addr; }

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

int pci_alloc_irq_vectors(struct pci_dev *pdev, unsigned int min_vecs, unsigned int max_vecs,
                          unsigned int flags)
{
    (void)pdev;
    (void)min_vecs;
    (void)max_vecs;
    (void)flags;
    return 1;
}

void pci_free_irq_vectors(struct pci_dev *pdev) { (void)pdev; }
int pci_irq_vector(struct pci_dev *pdev, unsigned int nr) { (void)pdev; (void)nr; return 0; }

int devm_request_threaded_irq(struct device *dev, unsigned int irq, void *handler, void *thread_fn,
                              unsigned long irqflags, const char *devname, void *dev_id)
{
    (void)dev; (void)irq; (void)handler; (void)thread_fn;
    (void)irqflags; (void)devname; (void)dev_id;
    return 0;
}

void devm_free_irq(struct device *dev, unsigned int irq, void *dev_id)
{
    (void)dev; (void)irq; (void)dev_id;
}

int dma_set_mask(struct device *dev, uint64_t mask) { (void)dev; (void)mask; return 0; }
int dma_set_coherent_mask(struct device *dev, uint64_t mask) { (void)dev; (void)mask; return 0; }

/* ── DMA ──────────────────────────────────────────────────────── */
#define RTW_DMA_PA 0xED000000UL
#define RTW_DMA_SZ 0x00800000UL
#define RTW_DMA_ALIGN 64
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
        if (i < g_dma_free_n &&
            g_dma_free[i - 1].off + g_dma_free[i - 1].size == g_dma_free[i].off) {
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
            KLOG_WARN_ONCE("[rtw89] dma exhausted: req=%u used=%u free_blocks=%d\n",
                           (unsigned)size, g_dma_off, g_dma_free_n);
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

int dma_mapping_error(struct device *dev, dma_addr_t addr) { (void)dev; (void)addr; return 0; }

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

unsigned int skb_headroom(const struct sk_buff *skb) { return (unsigned int)(skb->data - skb->head); }
unsigned int skb_tailroom(const struct sk_buff *skb) { return (unsigned int)(skb->end - skb->tail); }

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

int request_firmware_nowait(struct module *module, bool uevent, const char *name, struct device *dev,
                            gfp_t gfp, void *context,
                            void (*cont)(const struct firmware *fw, void *context))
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

int request_partial_firmware_into_buf(const struct firmware **fw, const char *name, struct device *dev,
                                      void *buf, size_t size, size_t offset)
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
   ── 上游代码要求的边角符号 ─────────────────────────────────────

   这些函数不是“随便加的”：每个都被编译进来的上游 .o 引用，删掉会在
   链接阶段报 undefined reference。按语义分三类：

   1) Avatar 没有对应机制，no-op 就是正确语义（热路径，不打日志）：
      local_bh_disable/enable（无 softirq/BH）
      napi_complete_done（RX 由 net-poll 手动轮询）
   2) 只在上游 deinit/debug 路径用，no-op 足够（DEBUG_ONCE）：
      napi_synchronize / synchronize_irq（没有 IRQ）
      init_dummy_netdev / seq_printf / seq_puts（dummy netdev/debugfs）
      cancel_delayed_work（delayed work 本身没实现，见 rtw89_os.h）
   3) 语义不完整，必须能看见（WARN_ONCE）：
      wait_for_completion_timeout（当前立即返回成功，并没有等 completion）
      dev_coredumpv（没有 coredump 后端，数据被丢弃）
*/
void local_bh_disable(void) { /* no softirq/BH in Avatar */ }
void local_bh_enable(void) { /* no softirq/BH in Avatar */ }

/* NAPI 由 wifi_data_path_poll() 手动驱动，complete 即返回 1。 */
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

/* 最小 completion：单一 waiter，done 是 0/1。 */
void complete_all(struct completion *x)
{
    if (x)
        x->done = 1;
}

/*
   上游 H2C 等待用它判断 completion；当前没有实现“等待”，直接返回
   非 0 让调用方继续。若这行在正常启动时打印，说明有路径依赖它，
   需要改成真正的 completion 等待（或改成轮询 H2C ACK）。
*/
unsigned long wait_for_completion_timeout(struct completion *x, unsigned long timeout)
{
    (void)x;
    (void)timeout;
    KLOG_WARN_ONCE("[rtw89] stub: wait_for_completion_timeout returns success without waiting\n");
    return 1;
}

/*
   delayed work 没有实现（rtw89_os.h 的 schedule_delayed_work 返回 0），
   所以“没有 pending work 可取消”是当前语义；返回 false 表示没取消。
*/
bool cancel_delayed_work(struct delayed_work *dwork)
{
    (void)dwork;
    KLOG_DEBUG_ONCE("[rtw89] stub: cancel_delayed_work (no delayed work)\n");
    return false;
}

/* 真正的分配，不是桩。 */
void *vzalloc(unsigned long size)
{
    return os_kzalloc((size_t)size);
}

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

/* debugfs/coex 调试输出；没有 debugfs 后端。 */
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
