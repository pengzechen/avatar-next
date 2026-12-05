/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   driver/blk/blk_cache.c — 4 KiB 粒度的块设备读缓存

   为什么放在块设备接口而不是 lwext4 的 ext4_bcache：
   lwext4 的 ext4_bcache 只用于元数据/间接块；文件数据在
   ext4_block_readbytes() 里直接 bdif->bread，绕过了它。所以把
   CONFIG_BLOCK_DEV_CACHE_SIZE 调大对 python/g++ 的库/模块读取没有帮助。
   这里在 bdev->bread 下面加一层纯读缓存，lwext4、ELF loader、
   file-backed mmap 都会经过。

   策略：
     - 只缓存 4 KiB 对齐、4 KiB 整数倍的读；零散小读直接下发；
     - 命中：memcpy 到调用方；
     - 未命中：调用方整段直读设备，再用 blk_cache_fill() 填充；
     - 写入：blk_cache_invalidate() 丢弃覆盖到的块（write-through，
       不保存脏数据，不改变掉电语义）；
     - LRU + 上限，数据页按需 kalloc_pages(1)，PMM 紧张时跳过缓存。
*/

#include "driver/blk_cache.h"
#include "mm/kmalloc.h"
#include "mm/mm_vm.h"
#include "spinlock.h"
#include "string.h"

#define BLK_CACHE_BLKS 24576U /* 24576 * 4 KiB = 96 MiB 上限 */
#define BLK_CACHE_HASH 32768U /* 2 的幂 */

struct blk_cache_entry {
    uint64_t blk; /* 4 KiB 块号 */
    uint8_t *data;
    struct blk_cache_entry *hnext;
    struct blk_cache_entry *lru_prev;
    struct blk_cache_entry *lru_next;
};

static struct blk_cache_entry g_entries[BLK_CACHE_BLKS];
static struct blk_cache_entry *g_hash[BLK_CACHE_HASH];
static struct blk_cache_entry *g_free_list;
static struct blk_cache_entry *g_lru_head;
static struct blk_cache_entry *g_lru_tail;
static spinlock_t g_blk_cache_lock = SPINLOCK_INIT;
static bool g_blk_cache_ready;
static uint32_t g_blk_cache_used;

static inline uint32_t blk_hash(uint64_t blk)
{
    return (uint32_t)(blk & (BLK_CACHE_HASH - 1U));
}

static struct blk_cache_entry *blk_find_locked(uint64_t blk)
{
    for (struct blk_cache_entry *e = g_hash[blk_hash(blk)]; e; e = e->hnext) {
        if (e->blk == blk)
            return e;
    }
    return NULL;
}

static void blk_lru_remove_locked(struct blk_cache_entry *e)
{
    if (e->lru_prev)
        e->lru_prev->lru_next = e->lru_next;
    else
        g_lru_head = e->lru_next;
    if (e->lru_next)
        e->lru_next->lru_prev = e->lru_prev;
    else
        g_lru_tail = e->lru_prev;
    e->lru_prev = e->lru_next = NULL;
}

static void blk_lru_push_locked(struct blk_cache_entry *e)
{
    e->lru_prev = NULL;
    e->lru_next = g_lru_head;
    if (g_lru_head)
        g_lru_head->lru_prev = e;
    g_lru_head = e;
    if (!g_lru_tail)
        g_lru_tail = e;
}

static void blk_hash_remove_locked(struct blk_cache_entry *e)
{
    uint32_t h = blk_hash(e->blk);
    struct blk_cache_entry **pp = &g_hash[h];

    while (*pp) {
        if (*pp == e) {
            *pp = e->hnext;
            e->hnext = NULL;
            return;
        }
        pp = &(*pp)->hnext;
    }
}

static void blk_hash_insert_locked(struct blk_cache_entry *e)
{
    uint32_t h = blk_hash(e->blk);
    e->hnext = g_hash[h];
    g_hash[h] = e;
}

static void blk_entry_drop_locked(struct blk_cache_entry *e)
{
    blk_hash_remove_locked(e);
    blk_lru_remove_locked(e);
    if (e->data) {
        kfree_pages(e->data, 1);
        e->data = NULL;
    }
    e->blk = ~0ULL;
    e->lru_next = g_free_list;
    g_free_list = e;
    if (g_blk_cache_used)
        g_blk_cache_used--;
}

/* 取一个空闲 entry，必要时淘汰 LRU 尾。调用者持锁。 */
static struct blk_cache_entry *blk_entry_alloc_locked(void)
{
    struct blk_cache_entry *e = g_free_list;

    if (e) {
        g_free_list = e->lru_next;
        e->lru_next = NULL;
    } else if (g_lru_tail) {
        e = g_lru_tail;
        blk_entry_drop_locked(e);
        /* drop 把 e 放回 free list 头部，再取出来 */
        g_free_list = e->lru_next;
        e->lru_next = NULL;
    } else {
        return NULL;
    }

    e->data = kalloc_pages(1);
    if (!e->data) {
        /* PMM 紧张：先把 entry 还回去，本块不缓存 */
        e->lru_next = g_free_list;
        g_free_list = e;
        return NULL;
    }

    g_blk_cache_used++;
    return e;
}

void blk_cache_init(void)
{
    uint64_t flags;

    spin_lock_irqsave(&g_blk_cache_lock, &flags);
    if (g_blk_cache_ready) {
        spin_unlock_irqrestore(&g_blk_cache_lock, flags);
        return;
    }

    g_free_list = NULL;
    g_lru_head = g_lru_tail = NULL;
    g_blk_cache_used = 0;
    memset(g_hash, 0, sizeof(g_hash));

    for (uint32_t i = 0; i < BLK_CACHE_BLKS; i++) {
        struct blk_cache_entry *e = &g_entries[i];
        e->blk = ~0ULL;
        e->data = NULL;
        e->hnext = NULL;
        e->lru_prev = e->lru_next = NULL;
        e->lru_next = g_free_list;
        g_free_list = e;
    }
    g_blk_cache_ready = true;

    spin_unlock_irqrestore(&g_blk_cache_lock, flags);
}

bool blk_cache_read(uint64_t lba512, void *buf, uint32_t sectors)
{
    uint64_t flags;
    uint64_t first;
    uint32_t n;

    if (!g_blk_cache_ready || !buf || sectors == 0 || (lba512 & 7U) != 0 || (sectors & 7U) != 0)
        return false;

    first = lba512 >> 3;
    n = sectors >> 3;

    spin_lock_irqsave(&g_blk_cache_lock, &flags);

    /* 先确认整段命中，避免拷一半发现 miss 又要回滚。 */
    for (uint32_t i = 0; i < n; i++) {
        if (!blk_find_locked(first + i)) {
            spin_unlock_irqrestore(&g_blk_cache_lock, flags);
            return false;
        }
    }

    for (uint32_t i = 0; i < n; i++) {
        struct blk_cache_entry *e = blk_find_locked(first + i);
        memcpy((uint8_t *)buf + (uint64_t)i * PAGE_SIZE, e->data, PAGE_SIZE);
        blk_lru_remove_locked(e);
        blk_lru_push_locked(e);
    }

    spin_unlock_irqrestore(&g_blk_cache_lock, flags);
    return true;
}

void blk_cache_fill(uint64_t lba512, const void *buf, uint32_t sectors)
{
    uint64_t flags;
    uint64_t first;
    uint32_t n;

    if (!g_blk_cache_ready || !buf || sectors == 0 || (lba512 & 7U) != 0 || (sectors & 7U) != 0)
        return;

    first = lba512 >> 3;
    n = sectors >> 3;

    spin_lock_irqsave(&g_blk_cache_lock, &flags);

    for (uint32_t i = 0; i < n; i++) {
        uint64_t blk = first + i;
        const uint8_t *src = (const uint8_t *)buf + (uint64_t)i * PAGE_SIZE;
        struct blk_cache_entry *e = blk_find_locked(blk);

        if (e) {
            memcpy(e->data, src, PAGE_SIZE);
            blk_lru_remove_locked(e);
            blk_lru_push_locked(e);
            continue;
        }

        e = blk_entry_alloc_locked();
        if (!e)
            continue; /* 内存不足：这块不缓存，读已经完成 */

        e->blk = blk;
        memcpy(e->data, src, PAGE_SIZE);
        blk_hash_insert_locked(e);
        blk_lru_push_locked(e);
    }

    spin_unlock_irqrestore(&g_blk_cache_lock, flags);
}

void blk_cache_invalidate(uint64_t lba512, uint32_t sectors)
{
    uint64_t flags;
    uint64_t first, last;

    if (!g_blk_cache_ready || sectors == 0)
        return;

    first = lba512 >> 3;
    last = (lba512 + sectors - 1U) >> 3;

    spin_lock_irqsave(&g_blk_cache_lock, &flags);
    for (uint64_t blk = first; blk <= last; blk++) {
        struct blk_cache_entry *e = blk_find_locked(blk);
        if (e)
            blk_entry_drop_locked(e);
    }
    spin_unlock_irqrestore(&g_blk_cache_lock, flags);
}
