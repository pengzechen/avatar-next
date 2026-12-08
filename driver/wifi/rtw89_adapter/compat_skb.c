/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   compat_skb.c — sk_buff 的最小实现

   上游只用 head/data/tail/end/len/next/prev/queue 这几项；数据缓冲从
   DMA 恒等区分配（设备能读，CPU 也能做未对齐访问）。没有 clone/frag/
   GSO 支持，调用点都在 rtw89 的固件/TX 路径里。
*/

#include "rtw89_os.h"
#include "compat_dma.h"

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
