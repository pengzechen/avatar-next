/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   rtw89_os.h — rtw89 硬件层在 Avatar OS 上的 Linux 兼容层（umbrella）

   上游 rtw89 只 include <linux/...>；本目录 linux/ 里的头都是薄 wrapper，
   统一 include 这个文件。它本身只负责两件事：include 子头，以及定义
   剩下的内核对象/内联助手/函数原型。

   已拆出去的子头：
     - rtw89_types.h：标量类型、属性/修饰、位/算术宏、字节序
     - rtw89_noop.h ：所有“语义不完整”的空实现（文件头有审计表）

   本文件保留：
     - 通用设施：list、自旋锁、内存/时间、日志与断言；
     - 内核对象：device / pci / netdev / skb / firmware / completion；
     - 位图、802.11/IP 结构体与内联助手；
     - 运行期函数原型（实现在 rtw89_adapter 的 .c 里）。

   约定：
     - 不改 ../rtw89/ 里的上游文件；
     - 函数先声明，实现在 rtw89_adapter 的 .c 里，按编译报错逐个补；
     - 热路径空实现（BH/NAPI）不打日志；语义不完整处在 .c 里 WARN_ONCE。

   文件结构（按出现顺序）：
     1. 通用设施：list、自旋锁、内存/时间、日志与断言
     2. 内核对象：device / pci / netdev / skb / firmware / completion
     3. 位图、802.11/IP 结构体与内联助手
     4. 运行期函数原型
*/

#ifndef RTW89_OS_H
#define RTW89_OS_H

#include "types.h"
#include "string.h"
#include "klog.h"
#include "spinlock.h"
#include "task/mutex.h"
#include "driver/time.h"
#include "arch.h"
#include "mm/page.h" /* PAGE_SIZE/PAGE_SHIFT/PAGE_MASK：不要在本头重复定义 */
#include "linux/errno.h"

#include "rtw89_types.h"
/* ── list ─────────────────────────────────────────────────────── */
struct list_head {
    struct list_head *next, *prev;
};

#define LIST_HEAD_INIT(name) { &(name), &(name) }
#define LIST_HEAD(name)      struct list_head name = LIST_HEAD_INIT(name)

static inline void INIT_LIST_HEAD(struct list_head *list)
{
    list->next = list;
    list->prev = list;
}

static inline void list_add(struct list_head *n, struct list_head *head)
{
    n->next = head->next;
    n->prev = head;
    head->next->prev = n;
    head->next = n;
}

static inline void list_add_tail(struct list_head *n, struct list_head *head)
{
    n->next = head;
    n->prev = head->prev;
    head->prev->next = n;
    head->prev = n;
}

static inline void list_del(struct list_head *entry)
{
    entry->next->prev = entry->prev;
    entry->prev->next = entry->next;
    entry->next = entry->prev = entry;
}

static inline bool list_empty(const struct list_head *head)
{
    return head->next == head;
}

static inline void list_del_init(struct list_head *entry)
{
    list_del(entry);
    INIT_LIST_HEAD(entry);
}

#define list_entry(ptr, type, member) container_of(ptr, type, member)

#define list_first_entry_or_null(ptr, type, member) \
    ({ \
        struct list_head *__h = (ptr)->next; \
        (__h != (ptr)) ? list_entry(__h, type, member) : NULL; \
    })
#define list_first_entry(ptr, type, member) list_entry((ptr)->next, type, member)
#define list_for_each(pos, head)            for (pos = (head)->next; pos != (head); pos = pos->next)
#define list_for_each_safe(pos, n, head) for (pos = (head)->next, n = pos->next; pos != (head); pos = n, n = pos->next)
#define list_for_each_entry(pos, head, member) \
    for (pos = list_entry((head)->next, __typeof__(*pos), member); &pos->member != (head); \
         pos = list_entry(pos->member.next, __typeof__(*pos), member))
#define list_for_each_entry_safe(pos, n, head, member) \
    for (pos = list_entry((head)->next, __typeof__(*pos), member), \
        n = list_entry(pos->member.next, __typeof__(*pos), member); \
         &pos->member != (head); pos = n, n = list_entry(n->member.next, __typeof__(*n), member))

/* ── 锁 ───────────────────────────────────────────────────────── */
#define spin_lock_init(l)  spinlock_init(l)
#define spin_lock_bh(l)    spin_lock(l)
#define spin_unlock_bh(l)  spin_unlock(l)
#define spin_lock_irq(l)   spin_lock(l)
#define spin_unlock_irq(l) spin_unlock(l)
/*
   Linux 的 spin_lock_irqsave(lock, flags) 把 flags 当值用；Avatar 的
   spin_lock_irqsave(lock, &flags) 要指针。不包一层的话，flags 的初值
   （常见是 0）会被当成指针解引用 —— rtw89_pci_enable_intr_lock 里
   直接 str 到 NULL。自引用宏不会递归展开，最终调的是下面的 inline 函数。
*/
#define spin_lock_irqsave(l, flags)      spin_lock_irqsave((l), (uint64_t *)&(flags))
#define spin_unlock_irqrestore(l, flags) spin_unlock_irqrestore((l), (flags))
#define mutex_destroy(m)                 ((void)(m))

/* ── 内存/延迟 ────────────────────────────────────────────────── */
#define GFP_KERNEL 0U
#define GFP_ATOMIC 0U
#define GFP_DMA    0U
#define __GFP_ZERO 0U
void *os_kmalloc(size_t size);
void *os_kzalloc(size_t size);
void os_kfree(const void *ptr);
void *os_vmalloc(size_t size);
void os_vfree(const void *ptr);
#define kmalloc(sz, g)    os_kmalloc(sz)
#define kzalloc(sz, g)    os_kzalloc(sz)
#define kcalloc(n, sz, g) os_kzalloc((n) * (sz))
void *kmemdup(const void *src, size_t len, gfp_t gfp);
#define kfree(p)                  os_kfree(p)
#define vmalloc(sz)               os_vmalloc(sz)
#define vfree(p)                  os_vfree(p)
#define vmalloc_user(sz)          os_vmalloc(sz)
#define msleep(ms)                timer_delay_ms(ms)
#define mdelay(ms)                timer_delay_ms(ms)
#define udelay(us)                timer_delay_us(us)
#define fsleep(us)                timer_delay_us((us) < 1000 ? (us) : 1000)
#define usleep_range(a, b)        timer_delay_us(a)
#define jiffies                   ((unsigned long)(timer_get_ns() / 10000000ULL))
#define msecs_to_jiffies(ms)      ((unsigned long)(ms) / 10U)
#define usecs_to_jiffies(us)      1UL
#define time_after(a, b)          ((long)((b) - (a)) < 0)
#define time_before(a, b)         time_after(b, a)
#define time_after_eq(a, b)       ((long)((a) - (b)) >= 0)
#define round_jiffies_relative(j) (j)

/* ── 打印/断言（最小实现） ────────────────────────────────────── */
/*
   WARN_ON_ONCE/WARN_ONCE 不是严格 once，BUG_ON 也不会 panic；它们只保证
   编译通过并打一条日志。不要拿它们当内核的完整性检查。
*/
#define dev_info(dev, fmt, ...)           KLOG_INFO(fmt, ##__VA_ARGS__)
#define dev_warn(dev, fmt, ...)           KLOG_WARN(fmt, ##__VA_ARGS__)
#define dev_err(dev, fmt, ...)            KLOG_ERROR(fmt, ##__VA_ARGS__)
#define dev_dbg(dev, fmt, ...)            KLOG_DRIVER(fmt, ##__VA_ARGS__)
#define dev_err_probe(dev, err, fmt, ...) (KLOG_ERROR(fmt, ##__VA_ARGS__), (err))
/*
   klog.h 已经提供 pr_info/pr_warn/pr_err（对象式宏，直接映射 KLOG_*），
   这里不再重复定义。只有 pr_debug 要覆盖：上游的调试日志希望带 driver
   模块标签（LOG_MODULES=driver 才显示），而 klog.h 的 pr_debug 是全局
   KLOG_DEBUG。
*/
#undef pr_debug
#define pr_debug(fmt, ...) KLOG_DRIVER(fmt, ##__VA_ARGS__)
#define WARN_ON(c) \
    ({ \
        int __c = !!(c); \
        if (__c) \
            KLOG_WARN("WARN_ON(%s)\n", #c); \
        __c; \
    })
#define WARN_ON_ONCE(c)        WARN_ON(c)
#define WARN_ONCE(c, fmt, ...) WARN_ON(c)
#define BUG_ON(c) \
    do { \
        if (c) { \
            KLOG_ERROR("BUG_ON(%s)\n", #c); \
        } \
    } while (0)
#define WARN(c, fmt, ...) WARN_ON(c)

/* ── PCI/IRQ 常量 ─────────────────────────────────────────────── */
#define NAPI_POLL_WEIGHT           64
#define IRQF_SHARED                0x80
#define PCI_EXP_LNKCTL             0x10
#define PCI_EXP_LNKCTL_ASPM_L1     BIT(1)
#define PCI_EXP_LNKCTL_CLKREQ_EN   BIT(8)
#define PCI_EXT_CAP_ID_L1SS        0x1E
#define PCI_L1SS_CTL1              0x04
#define PCI_L1SS_CTL1_L1SS_MASK    0x0F
#define PCI_IRQ_LEGACY             BIT(0)
#define PCI_IRQ_MSI                BIT(1)
#define PCI_IRQ_MSIX               BIT(2)
#define PCI_IRQ_ALL_TYPES          (PCI_IRQ_LEGACY | PCI_IRQ_MSI | PCI_IRQ_MSIX)
#define pci_irq_get_affinity(p, n) NULL
#define IRQ_HANDLED                1
#define IRQ_NONE                   0
#define IRQ_WAKE_THREAD            2

/* ── device / pci ─────────────────────────────────────────────── */
struct device {
    const char *init_name;
    void *parent;
    u32 id;
};

struct pci_bus {
    unsigned int number;
};

struct net_device {
    u8 dev_addr[ETH_ALEN];
    u8 addr_len;
    unsigned int mtu;
    void *priv;
};

struct napi_struct {
    int dummy;
    unsigned long state;
};

struct pci_dev {
    struct device dev;
    struct pci_bus *bus;
    uintptr_t cfg_base; /* 内核里指向 config 窗口的 VA，由 port 层设置 */
    uintptr_t bar[6];   /* BAR 的 CPU VA（由 port 层设置） */
    void *drvdata;
    unsigned int irq;
    u16 vendor;
    u16 device;
    u16 subsystem_vendor;
    u16 subsystem_device;
    u8 revision;
    unsigned int devfn;
    unsigned int msi_enabled : 1;
    unsigned int msix_enabled : 1;
    int no_msi;
};

#define PCI_DEVFN(slot, func)       ((((slot) & 0x1f) << 3) | ((func) & 0x7))
#define PCI_SLOT(devfn)             (((devfn) >> 3) & 0x1f)
#define PCI_FUNC(devfn)             ((devfn) & 0x7)
#define PCI_VENDOR_ID_REALTEK       0x10ec
#define PCI_ANY_ID                  (~0)
#define PCI_DEVICE(v, d)            .vendor = (v), .device = (d)
#define PCI_DEVICE_DATA(v, d, data) PCI_DEVICE(v, d)
#define PCI_VDEVICE(v, d)           PCI_DEVICE(PCI_VENDOR_ID_##v, d)
#define PCI_DEVICE_TABLE(t, n)
#define pci_dev_id(pdev) ((u32)(((pdev)->bus->number << 8) | (pdev)->devfn))
#define to_pci_dev(d)    container_of(d, struct pci_dev, dev)
/* 空实现：没有 iomem resource tree；BAR 长度/起址由板级 pdev->bar 提供。 */
#define pci_resource_start(p, b) 0UL
#define pci_resource_len(p, b)   0UL
#define pci_resource_flags(p, b) 0UL
#define IORESOURCE_MEM           0x200
#define pci_set_drvdata(p, d)    ((p)->drvdata = (d))
#define pci_get_drvdata(p)       ((p)->drvdata)
#define pci_name(p)              "rtw89"

struct device_driver {
    const char *name;
    void *pm;
};

struct seq_file {
    int dummy;
};

struct pci_driver {
    struct device_driver driver;
    const char *name;
    const struct pci_device_id *id_table;
    int (*probe)(struct pci_dev *pdev, const struct pci_device_id *id);
    void (*remove)(struct pci_dev *pdev);
};

struct pci_device_id {
    u32 vendor, device;
    u32 subvendor, subdevice;
    u32 class, class_mask;
    kernel_ulong_t driver_data;
};

/* ── workqueue ────────────────────────────────────────────────── */
struct work_struct {
    void (*func)(struct work_struct *work);
    int scheduled;
};

struct delayed_work {
    struct work_struct work;
    unsigned long delay_ms;
    unsigned long expires;
};

struct workqueue_struct {
    int dummy;
};

/* ── skb ──────────────────────────────────────────────────────── */
struct sk_buff {
    struct sk_buff *next, *prev;
    u8 cb[48];
    u16 protocol;
    unsigned char *head, *data, *tail, *end;
    unsigned int len;
    unsigned int data_len;
    u16 queue_mapping;
    u8 ip_summed;
    u32 priority;
    void *dev;
    dma_addr_t dma; /* alloc_skb 从恒等 DMA 区分配的物理地址 */
    u32 dma_size;   /* 对齐后的分配长度；kfree_skb 用它归还 */
};

struct sk_buff_head {
    struct sk_buff *next, *prev;
    u32 qlen;
    spinlock_t lock;
};

struct sk_buff *alloc_skb(unsigned int size, gfp_t gfp);
struct sk_buff *dev_alloc_skb(unsigned int size);
void kfree_skb(struct sk_buff *skb);
#define dev_kfree_skb_any(s) kfree_skb(s)
#define dev_kfree_skb(s)     kfree_skb(s)
#define consume_skb(s)       kfree_skb(s)
/*
   与 Linux 6.2.15 一致，skb_put/push/pull 返回 void *。
   上游有 `he = skb_push(skb, sizeof(*he));` 这种把结果直接赋给
   struct X * 的写法，返回 unsigned char * 会触发
   -Wincompatible-pointer-types（上游 skbuff.h 本身就是 void *）。
*/
void *skb_put(struct sk_buff *skb, unsigned int len);
static inline void *skb_put_zero(struct sk_buff *skb, unsigned int len)
{
    void *p = skb_put(skb, len);

    if (p)
        memset(p, 0, len);
    return p;
}
void *skb_push(struct sk_buff *skb, unsigned int len);
void *skb_pull(struct sk_buff *skb, unsigned int len);
void skb_reserve(struct sk_buff *skb, int len);
void skb_put_data(struct sk_buff *skb, const void *data, unsigned int len);
unsigned int skb_headroom(const struct sk_buff *skb);
unsigned int skb_tailroom(const struct sk_buff *skb);
struct sk_buff *skb_copy(const struct sk_buff *skb, gfp_t gfp);
void skb_queue_head_init(struct sk_buff_head *list);
void skb_unlink(struct sk_buff *skb, struct sk_buff_head *list);
/*
   Linux 的 skb_queue_head() / skb_queue_splice_tail_init() 没有提供：
   本驱动子集不用它们。将来用到时在 compat_skb.c 里补实现，别只加声明。
*/
#define skb_queue_walk_safe(list, skb, tmp) \
    for (skb = (list)->next, tmp = skb->next; skb != (struct sk_buff *)(list); skb = tmp, tmp = skb->next)
void skb_queue_tail(struct sk_buff_head *list, struct sk_buff *skb);
struct sk_buff *skb_dequeue(struct sk_buff_head *list);
#define skb_queue_empty(l)   ((l)->qlen == 0)
#define skb_queue_len(l)     ((l)->qlen)
#define skb_queue_walk(l, s) for (s = (l)->next; s != (struct sk_buff *)(l); s = s->next)
#define skb_peek(l)          ((l)->next)

/* ── firmware / iopoll ────────────────────────────────────────── */
struct firmware {
    size_t size;
    const u8 *data;
};

struct completion {
    int done;
};

/* ── completion（最小实现；wait_for_completion 是同步 no-op） ── */
/*
   request_firmware_nowait() 是同步回调，返回前 completion 已经 ready，
   所以 wait_for_completion 直接返回。若将来改成异步加载，这里必须实现
   真正的等待，否则 fw.c 会读到未完成的 firmware。
*/
#define init_completion(c) \
    do { \
        (c)->done = 0; \
    } while (0)
#define wait_for_completion(c) RTW89_NOOP()
#define complete(c) \
    do { \
        (c)->done = 1; \
    } while (0)
#define reinit_completion(c) init_completion(c)

#define read_poll_timeout(op, val, cond, sleep_us, timeout_us, sleep_before_read, args...) \
    ({ \
        unsigned long __t0 = timer_get_ns() / 1000UL; \
        int __ret = 0; \
        for (;;) { \
            val = op(args); \
            if (cond) { \
                __ret = 0; \
                break; \
            } \
            if ((timer_get_ns() / 1000UL) - __t0 > (unsigned long)(timeout_us)) { \
                __ret = 1; \
                break; \
            } \
            if (sleep_us) \
                timer_delay_us(sleep_us); \
        } \
        __ret; \
    })

#define read_poll_timeout_atomic(op, val, cond, sleep_us, timeout_us, sleep_before_read, args...) \
    read_poll_timeout(op, val, cond, sleep_us, timeout_us, sleep_before_read, args)

/* ── bitmap ──────────────────────────────────────────────────── */
static inline void bitmap_zero(unsigned long *dst, unsigned int nbits)
{
    unsigned int n = (nbits + 63U) / 64U;
    for (unsigned int i = 0; i < n; i++)
        dst[i] = 0;
}

static inline void set_bit(int nr, volatile unsigned long *addr)
{
    addr[nr / 64] |= (1UL << (nr % 64));
}

static inline void clear_bit(int nr, volatile unsigned long *addr)
{
    addr[nr / 64] &= ~(1UL << (nr % 64));
}

static inline int test_bit(int nr, const volatile unsigned long *addr)
{
    return (addr[nr / 64] >> (nr % 64)) & 1U;
}

static inline unsigned long find_first_bit(const unsigned long *addr, unsigned long size)
{
    for (unsigned long i = 0; i < size; i++)
        if (test_bit((int)i, addr))
            return i;
    return size;
}

static inline unsigned long find_next_bit(const unsigned long *addr, unsigned long size, unsigned long offset)
{
    for (unsigned long i = offset; i < size; i++)
        if (test_bit((int)i, addr))
            return i;
    return size;
}

#define for_each_set_bit(bit, addr, size) \
    for ((bit) = find_first_bit((addr), (size)); (unsigned long)(bit) < (unsigned long)(size); \
         (bit) = find_next_bit((addr), (size), (unsigned long)(bit) + 1))

/* ── 以太网/802.11 基础常量（mac80211.h 里还会补结构体）──────────── */

struct iphdr {
    u8 ihl_version;
    u8 tos;
    u16 tot_len;
    u16 id;
    u16 frag_off;
    u8 ttl;
    u8 protocol;
    u16 check;
    u32 saddr;
    u32 daddr;
} PACKED;

struct udphdr {
    u16 source;
    u16 dest;
    u16 len;
    u16 check;
} PACKED;

#define ip_hdr(skb)   ((struct iphdr *)((skb)->data))
#define udp_hdr(skb)  ((struct udphdr *)((skb)->data))
#define ipv6_hdr(skb) ((skb)->data)

struct ieee80211_hdr {
    u16 frame_control;
    u16 duration_id;
    u8 addr1[ETH_ALEN];
    u8 addr2[ETH_ALEN];
    u8 addr3[ETH_ALEN];
    u16 seq_ctrl;
} PACKED;

static inline bool ieee80211_has_tods(u16 fc)
{
    return (fc & 0x0100U) != 0;
}

static inline bool ieee80211_has_fromds(u16 fc)
{
    return (fc & 0x0200U) != 0;
}

/* ── Linux 内联助手（必须有定义，否则上游会生成外部引用）────── */

static inline int __ffs(unsigned long x)
{
    return __builtin_ctzl(x);
}
static inline int __fls(unsigned long x)
{
    return 63 - __builtin_clzl(x);
}
static inline unsigned int hweight8(u8 x)
{
    return (unsigned)__builtin_popcount(x);
}
static inline unsigned int hweight16(u16 x)
{
    return (unsigned)__builtin_popcount(x);
}
static inline unsigned int hweight32(u32 x)
{
    return (unsigned)__builtin_popcount(x);
}
static inline int ilog2(u64 x)
{
    return 63 - __builtin_clzll(x);
}

static inline s32 sign_extend32(u32 value, u8 index)
{
    u8 shift = 31 - index;
    return (s32)(value << shift) >> shift;
}

static inline void atomic_set(atomic_t *v, int i)
{
    v->counter = i;
}
static inline int atomic_cmpxchg(atomic_t *v, int old, int newv)
{
    int oldval = v->counter;
    if (oldval == old)
        v->counter = newv;
    return oldval;
}

static inline unsigned int bitmap_weight(const unsigned long *src, unsigned int nbits)
{
    unsigned int w = 0;
    for (unsigned int i = 0; i < nbits; i++)
        w += (src[i / 64] >> (i % 64)) & 1U;
    return w;
}

static inline unsigned long find_first_zero_bit(const unsigned long *addr, unsigned long size)
{
    for (unsigned long i = 0; i < size; i++)
        if (!test_bit((int)i, addr))
            return i;
    return size;
}

static inline unsigned long find_next_zero_bit(const unsigned long *addr, unsigned long size, unsigned long offset)
{
    for (unsigned long i = offset; i < size; i++)
        if (!test_bit((int)i, addr))
            return i;
    return size;
}

static inline int test_and_set_bit(int nr, volatile unsigned long *addr)
{
    int old = test_bit(nr, addr);
    set_bit(nr, addr);
    return old;
}

static inline int test_and_clear_bit(int nr, volatile unsigned long *addr)
{
    int old = test_bit(nr, addr);
    clear_bit(nr, addr);
    return old;
}

static inline void ether_addr_copy(u8 *dst, const u8 *src)
{
    memcpy(dst, src, ETH_ALEN);
}
/* Linux 里是 linux/etherdevice.h 的 static inline；rtw89/util.h 用到。 */
static inline void eth_zero_addr(u8 *addr)
{
    memset(addr, 0x00, ETH_ALEN);
}
static inline bool ether_addr_equal(const u8 *a, const u8 *b)
{
    return memcmp(a, b, ETH_ALEN) == 0;
}
static inline bool is_broadcast_ether_addr(const u8 *a)
{
    for (int i = 0; i < ETH_ALEN; i++)
        if (a[i] != 0xff)
            return false;
    return true;
}
static inline bool is_multicast_ether_addr(const u8 *a)
{
    return (a[0] & 1) != 0;
}

static inline __le16 le16p_replace_bits(__le16 *p, u16 v, u16 mask)
{
    u16 val = (u16)*p;
    val = (u16)((val & ~mask) | FIELD_PREP(mask, v));
    *p = (__le16)val;
    return *p;
}
static inline __le32 le32_encode_bits(u32 v, u32 mask)
{
    return (__le32)((v << __builtin_ctzll(mask)) & mask);
}
static inline u32 u32_get_bits(u32 v, u32 mask)
{
    return (v & mask) >> __builtin_ctzll(mask);
}
static inline u32 u32_encode_bits(u32 v, u32 mask)
{
    return (v << __builtin_ctzll(mask)) & mask;
}
static inline void u32p_replace_bits(u32 *p, u32 v, u32 mask)
{
    *p = (*p & ~mask) | FIELD_PREP(mask, v);
}
static inline u32 u32_replace_bits(u32 v, u32 val, u32 mask)
{
    return (v & ~mask) | FIELD_PREP(mask, val);
}
static inline u8 u8p_replace_bits(u8 *p, u8 v, u8 mask)
{
    *p = (u8)((*p & ~mask) | FIELD_PREP(mask, v));
    return *p;
}
static inline u16 u16_replace_bits(u16 v, u16 val, u16 mask)
{
    return (u16)((v & ~mask) | FIELD_PREP(mask, val));
}
static inline u8 u8_encode_bits(u8 v, u8 mask)
{
    return (u8)((v << __builtin_ctz((unsigned)mask)) & mask);
}
static inline u16 u16_encode_bits(u16 v, u16 mask)
{
    return (u16)((v << __builtin_ctz((unsigned)mask)) & mask);
}
static inline u64 u64_encode_bits(u64 v, u64 mask)
{
    return (v << __builtin_ctzll(mask)) & mask;
}
static inline u32 le64_get_bits(__le64 v, u32 mask)
{
    return (u32)(((u64)v & mask) >> __builtin_ctzll(mask));
}

/* ── 运行期函数原型（返回指针/64-bit 的必须显式声明）──────────
   否则调用点按隐式 int 处理，返回值会被截断成 32 位再符号扩展：
   0xffff0000ed000000 -> 0xffffffffed000000，正好是 M1d 第一次
   上板时 rtw89_pci_probe 里 dma_alloc_coherent 的崩溃地址。 */

void *pci_iomap(struct pci_dev *pdev, int bar, unsigned long maxlen);
void pci_iounmap(struct pci_dev *pdev, void *addr);
int pci_enable_device(struct pci_dev *pdev);
void pci_disable_device(struct pci_dev *pdev);
void pci_set_master(struct pci_dev *pdev);
void pci_clear_master(struct pci_dev *pdev);
int pci_request_regions(struct pci_dev *pdev, const char *name);
void pci_release_regions(struct pci_dev *pdev);
int pci_read_config_dword(struct pci_dev *pdev, int where, u32 *val);
int pci_read_config_byte(struct pci_dev *pdev, int where, u8 *val);
int pci_write_config_byte(struct pci_dev *pdev, int where, u8 val);
int pci_write_config_dword(struct pci_dev *pdev, int where, u32 val);
int pcie_capability_read_word(struct pci_dev *pdev, int pos, u16 *val);
int pci_find_ext_capability(struct pci_dev *pdev, int cap);

enum dma_data_direction {
    DMA_BIDIRECTIONAL = 0,
    DMA_TO_DEVICE = 1,
    DMA_FROM_DEVICE = 2,
    DMA_NONE = 3,
};

void *dma_alloc_coherent(struct device *dev, size_t size, dma_addr_t *dma_handle, gfp_t flag);
void dma_free_coherent(struct device *dev, size_t size, void *cpu_addr, dma_addr_t dma_handle);
dma_addr_t dma_map_single(struct device *dev, void *ptr, size_t size, enum dma_data_direction dir);
void dma_unmap_single(struct device *dev, dma_addr_t addr, size_t size, enum dma_data_direction dir);
void dma_sync_single_for_cpu(struct device *dev, dma_addr_t addr, size_t size, enum dma_data_direction dir);
void dma_sync_single_for_device(struct device *dev, dma_addr_t addr, size_t size, enum dma_data_direction dir);
int dma_mapping_error(struct device *dev, dma_addr_t addr);
int dma_set_mask(struct device *dev, u64 mask);
int dma_set_coherent_mask(struct device *dev, u64 mask);
void *vzalloc(unsigned long size);

s64 ktime_get_ns(void);
u32 get_random_u32(void);
void get_random_mask_addr(u8 *addr, const u8 *addr_mask, const u8 *mask);
int init_dummy_netdev(struct net_device *dev);

/* ── 运行期函数原型（续）─────────────────────────────────────────
   下面这些曾经只靠隐式声明：调用点按 int 处理返回值，但绝大多数实现
   返回指针/64 位/宽度敏感的值，正是上面的截断事故类别。分组说明：
     · MMIO 访问器          实现在 hci.c（rtw89 PCIe BAR 窗口）
     · 内核对象 shim        实现在 linux_compat.c / compat_pci.c
     · 固件加载            实现在 linux_compat.c
*/
u8 readb(const volatile void *addr);
u16 readw(const volatile void *addr);
u32 readl(const volatile void *addr);
void writeb(u8 val, volatile void *addr);
void writew(u16 val, volatile void *addr);
void writel(u32 val, volatile void *addr);

void *dev_get_drvdata(const struct device *dev);
void local_bh_disable(void);
void local_bh_enable(void);
int napi_complete_done(struct napi_struct *n, int work);
void napi_synchronize(const struct napi_struct *n);
void synchronize_irq(unsigned int irq);
void complete_all(struct completion *x);
unsigned long wait_for_completion_timeout(struct completion *x, unsigned long timeout);
bool cancel_delayed_work(struct delayed_work *dwork);
void dev_coredumpv(void *dev, void *skb, unsigned long len, unsigned int gfp);
int seq_printf(struct seq_file *m, const char *fmt, ...);
int seq_puts(struct seq_file *m, const char *s);

/* request_firmware() 的完整版本没有实现：唯一的调用点在
   IS_ENABLED(CONFIG_SECURITY_LOADPIN_ENFORCE) 为假的分支（=0）里，是
   死代码。真启用 loadpin 时必须补实现，届时链接期会报缺符号。 */
struct module; /* 只需要指针；THIS_MODULE 恒为 NULL（见 rtw89_noop.h） */
int request_firmware(const struct firmware **fw, const char *name, struct device *dev);
int request_partial_firmware_into_buf(const struct firmware **fw, const char *name, struct device *dev, void *buf,
                                      size_t size, size_t offset);
int request_firmware_nowait(struct module *module, bool uevent, const char *name, struct device *dev, gfp_t gfp,
                            void *context, void (*cont)(const struct firmware *fw, void *context));
void release_firmware(const struct firmware *fw);

int pci_alloc_irq_vectors(struct pci_dev *pdev, unsigned int min_vecs, unsigned int max_vecs, unsigned int flags);
void pci_free_irq_vectors(struct pci_dev *pdev);
int devm_request_threaded_irq(struct device *dev, unsigned int irq, void *handler, void *thread_fn,
                              unsigned long irqflags, const char *devname, void *dev_id);
void devm_free_irq(struct device *dev, unsigned int irq, void *dev_id);

#include "rtw89_noop.h"

#endif /* RTW89_OS_H */
