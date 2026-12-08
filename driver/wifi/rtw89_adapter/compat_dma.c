/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   compat_dma.c — DMA shim

   DMA 缓冲固定在 0xED000000 的 32-bit 恒等区（Normal Non-Cacheable），
   没有 IOMMU 参与；分配器带按地址排序、可合并的 free list。map/unmap
   退化成 cache clean/invalidate（见 MMIO/CACHE 文档）。

   dma_set_mask()/dma_set_coherent_mask() 也在这里：恒等区本来就是
   32-bit，不需要协商，两个函数只是让上游 setup_mapping 流程继续。
*/

#include "rtw89_os.h"

#include "mm/mm_vm.h"
#include "cache.h"
#include "compat_dma.h"

/* ── DMA ──────────────────────────────────────────────────────── */
#define RTW_DMA_PA       0xED000000UL
#define RTW_DMA_SZ       0x00800000UL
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
