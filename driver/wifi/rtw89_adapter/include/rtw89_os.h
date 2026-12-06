/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   rtw89_os.h — rtw89 硬件层在 Avatar OS 上的 Linux 兼容层（第一版）

   这是"让上游 rtw89 的 C 代码能编译"的最小类型/宏/函数声明集合，
   不是完整的 Linux。真正会执行的只有 PCIe / 固件下载 / MAC 初始化
   这条路径；mac80211 相关的结构体只是占位，用来满足编译。

   约定：
     - 不改 ../rtw89/ 里的上游文件；
     - 所有 Linux 头（linux/pci.h 等）都是本目录下的一层薄 wrapper，
       统一 include 这个文件；
     - 函数先声明，实现放 ../rtw89_adapter/*.c，按编译报错逐个补。

   空实现按用途分组，每组上方写明“为什么可以 no-op / 什么时候必须补”：
     - 调试/锁断言：没有 lockdep/RTNL；
     - RCU：没有 RCU，单线程/锁保护；
     - 模块/导出：静态链接；
     - workqueue：没有 delayed work 调度；
     - IRQ/tasklet/NAPI/netdev：polling 模式，没有 IRQ；
     - completion：request_firmware_nowait 是同步回调；
     - devm/PCI resource：没有 devm/resource tree。
   热路径空实现（BH/NAPI）不打日志；语义不完整处在 .c 里 WARN_ONCE。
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
#include "linux/errno.h"

/*
   空动作：集中表示“这个 Linux API 对当前实现没有动作”。
   用它代替每个宏各写一遍 do { } while (0)，便于搜索/审计。
*/
#define RTW89_NOOP() ((void)0)

/* ── Linux 标量类型 ───────────────────────────────────────────── */
typedef uint8_t u8;
typedef int8_t s8;
typedef uint16_t u16;
typedef int16_t s16;
typedef uint32_t u32;
typedef int32_t s32;
typedef uint64_t u64;
typedef int64_t s64;

typedef uint8_t __u8;
typedef int8_t __s8;
typedef uint16_t __u16;
typedef int16_t __s16;
typedef uint32_t __u32;
typedef int32_t __s32;
typedef uint64_t __u64;
typedef int64_t __s64;

typedef uint16_t __le16;
typedef uint32_t __le32;
typedef uint64_t __le64;
typedef uint16_t __be16;
typedef uint32_t __be32;
typedef uint64_t __be64;
typedef uint16_t __sum16;

typedef uintptr_t dma_addr_t;
typedef uint64_t phys_addr_t;
typedef unsigned int gfp_t;
typedef int irqreturn_t;
typedef unsigned long kernel_ulong_t;

typedef struct {
    int counter;
} atomic_t;

typedef struct {
    int64_t counter;
} atomic64_t;

static inline int64_t atomic64_read(const atomic64_t *v)
{
    return v->counter;
}

static inline void atomic64_set(atomic64_t *v, int64_t i)
{
    v->counter = i;
}

static inline int64_t atomic64_inc_return(atomic64_t *v)
{
    return ++v->counter;
}

#ifndef ETH_ALEN
#define ETH_ALEN 6
#endif
#ifndef ETH_HLEN
#define ETH_HLEN 14
#endif

/* ── 属性/修饰 ────────────────────────────────────────────────── */
#ifndef __packed
#define __packed PACKED
#endif
#define __aligned(x) __attribute__((aligned(x)))
#define __iomem
#define __force
#define __bitwise
#define __user
#define __rcu
#define __must_check
#define __maybe_unused UNUSED
#define __init
#define __exit
#define __ref
#define __always_inline       inline __attribute__((always_inline))
#define noinline              __attribute__((noinline))
#define __printf(a, b)        __attribute__((format(printf, a, b)))
#define fallthrough           __attribute__((fallthrough))
#define ____cacheline_aligned __attribute__((aligned(64)))

#ifndef likely
#define likely(x)   __builtin_expect(!!(x), 1)
#define unlikely(x) __builtin_expect(!!(x), 0)
#endif

/* ── 位/算术宏 ────────────────────────────────────────────────── */
#ifndef GENMASK
#define GENMASK(h, l) (((~0UL) << (l)) & (~0UL >> (63 - (h))))
#endif
#ifndef GENMASK_ULL
#define GENMASK_ULL(h, l) (((~0ULL) << (l)) & (~0ULL >> (63 - (h))))
#endif
#ifndef FIELD_PREP
#define FIELD_PREP(mask, val) (((mask) & ((val) << __builtin_ctzll(mask))))
#endif
#ifndef FIELD_GET
#define FIELD_GET(mask, val) (((val) & (mask)) >> __builtin_ctzll(mask))
#endif

#define lower_32_bits(n)           ((u32)((n) & 0xffffffffU))
#define upper_32_bits(n)           ((u32)(((n) >> 16) >> 16))
#define IS_ERR_OR_NULL(p)          (!(p))
#define PTR_ERR(p)                 (-1L)
#define ERR_PTR(e)                 ((void *)(long)(e))
#define IS_ERR(p)                  (0)
#define UINT_MAX                   0xffffffffU
#define S8_MIN                     (-128)
#define S8_MAX                     127
#define U8_MAX                     255U
#define S16_MIN                    (-32768)
#define S16_MAX                    32767
#define U16_MAX                    65535U
#define S32_MIN                    (-2147483647 - 1)
#define S32_MAX                    2147483647
#define U32_MAX                    0xffffffffU
#define INT_MAX                    0x7fffffff
#define MAX_ORDER                  11
#define PAGE_SHIFT                 12
#define PAGE_SIZE                  4096UL
#define HZ                         100U
#define DEFINE_MUTEX(m)            struct mutex m = { 0 }
#define DECLARE_BITMAP(name, bits) unsigned long name[((bits) + 63) / 64]
#define BITS_PER_LONG              64
#define BITS_TO_LONGS(n)           (((n) + 63) / 64)
#ifndef round_up
#define round_up(x, y) ((((x) + (y) - 1) / (y)) * (y))
#endif
#define ALIGN(x, a)          ALIGN_UP(x, a)
#define __ALIGN_KERNEL(x, a) ALIGN_UP(x, a)
#define min_t(t, a, b)       ((t)(a) < (t)(b) ? (t)(a) : (t)(b))
#define clamp_t(t, v, lo, hi) \
    ({ \
        t __v = (t)(v); \
        __v < (t)(lo) ? (t)(lo) : (__v > (t)(hi) ? (t)(hi) : __v); \
    })
#define clamp_val(v, lo, hi) clamp_t(__typeof__(v), v, lo, hi)
#define IS_ENABLED(x)        0
#ifndef static_assert
#define static_assert _Static_assert
#endif

enum dma_data_direction {
    DMA_BIDIRECTIONAL = 0,
    DMA_TO_DEVICE = 1,
    DMA_FROM_DEVICE = 2,
    DMA_NONE = 3,
};
#define max_t(t, a, b) ((t)(a) > (t)(b) ? (t)(a) : (t)(b))

/* 字节序：RK3588 是 little-endian */
#define cpu_to_le16(x) ((__le16)(x))
#define htons(x)       cpu_to_be16(x)
#define ntohs(x)       be16_to_cpu(x)
#define ip_hdr(skb)    ((struct iphdr *)((skb)->data))
#define udp_hdr(skb)   ((struct udphdr *)((skb)->data))
#define ipv6_hdr(skb)  ((skb)->data)
#define le16_to_cpu(x) ((u16)(x))
#define cpu_to_le32(x) ((__le32)(x))
#define le32_to_cpu(x) ((u32)(x))
#define cpu_to_le64(x) ((__le64)(x))
#define le64_to_cpu(x) ((u64)(x))
#define cpu_to_be16(x) ((__be16)(((x) >> 8) | (((x) & 0xff) << 8)))
#define cpu_to_be32(x) ((__be32)__builtin_bswap32((u32)(x)))
#define be16_to_cpu(x) cpu_to_be16(x)
#define be32_to_cpu(x) __builtin_bswap32((u32)(x))

static inline u32 le32_get_bits(__le32 v, u32 mask)
{
    return ((u32)v & mask) >> __builtin_ctzll(mask);
}

static inline void le32p_replace_bits(__le32 *p, u32 v, u32 mask)
{
    u32 val = (u32)*p;
    val &= ~mask;
    val |= FIELD_PREP(mask, v);
    *p = (__le32)val;
}

static inline __le16 le16_encode_bits(u16 v, u16 mask)
{
    return (__le16)(((u32)v << __builtin_ctz((unsigned)mask)) & mask);
}

static inline u16 le16_get_bits(__le16 v, u16 mask)
{
    return (u16)(((u16)v & mask) >> __builtin_ctz((unsigned)mask));
}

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
#define spin_lock_irqsave(l, flags)      spin_lock_irqsave((l), &(flags))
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
#define kfree(p)             os_kfree(p)
#define vmalloc(sz)          os_vmalloc(sz)
#define vfree(p)             os_vfree(p)
#define vmalloc_user(sz)     os_vmalloc(sz)
#define msleep(ms)           timer_delay_ms(ms)
#define mdelay(ms)           timer_delay_ms(ms)
#define udelay(us)           timer_delay_us(us)
#define fsleep(us)           timer_delay_us((us) < 1000 ? (us) : 1000)
#define usleep_range(a, b)   timer_delay_us(a)
#define jiffies              ((unsigned long)(timer_get_ns() / 10000000ULL))
#define msecs_to_jiffies(ms) ((unsigned long)(ms) / 10U)
#define usecs_to_jiffies(us) 1UL
#define time_after(a, b)     ((long)((b) - (a)) < 0)
#define time_before(a, b)    time_after(b, a)
#define time_after_eq(a, b)  ((long)((a) - (b)) >= 0)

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
#define pr_info(fmt, ...)                 KLOG_INFO(fmt, ##__VA_ARGS__)
#define pr_warn(fmt, ...)                 KLOG_WARN(fmt, ##__VA_ARGS__)
#define pr_err(fmt, ...)                  KLOG_ERROR(fmt, ##__VA_ARGS__)
#define pr_debug(fmt, ...)                KLOG_DRIVER(fmt, ##__VA_ARGS__)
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

/* ── 空实现：调试/锁断言（没有 lockdep/RTNL） ───────────────── */
/*
   might_sleep/lockdep/ASSERT_RTNL 只用于上游标注“这里可能睡眠/持锁”，
   Avatar 没有 lockdep 和 RTNL，保留为空宏；不要把它们当成运行时检查。
*/
#define might_sleep()          RTW89_NOOP()
#define lockdep_assert_held(l) RTW89_NOOP()
#define ASSERT_RTNL()          RTW89_NOOP()

/* ── 空实现：模块/导出（静态链接，模块元数据全部丢弃） ───────── */
#define EXPORT_SYMBOL(s)
#define EXPORT_SYMBOL_GPL(s)
#define THIS_MODULE NULL
#define MODULE_LICENSE(l)
#define MODULE_DESCRIPTION(d)
#define MODULE_AUTHOR(a)
#define MODULE_DEVICE_TABLE(t, n)
#define MODULE_FIRMWARE(f)
#define MODULE_PARM_DESC(a, b)
#define module_param(n, t, p)
#define module_param_named(a, b, c, d)
#define module_init(f)
#define module_exit(f)
#define KBUILD_MODNAME "rtw89"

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

/* ── 空实现：RCU（没有 RCU，读侧由单线程/锁保护） ─────────────── */
#define rcu_dereference(p)       (p)
#define rcu_assign_pointer(p, v) ((p) = (v))
#define rcu_read_lock()          RTW89_NOOP()
#define rcu_read_unlock()        RTW89_NOOP()
#define synchronize_rcu()        RTW89_NOOP()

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

/* ── 空实现：workqueue（schedule 不排队，cancel/flush no-op） ── */
/*
   当前没有 delayed work 调度器：schedule/queue 返回 0，cancel/flush 只是
   让上游 deinit/coex 流程继续。coex/ps 的 delayed work 不会真的执行；
   将来做 AP/coex 时必须补一个真正的 workqueue。
*/
#define INIT_WORK(w, f) \
    do { \
        (w)->func = (f); \
        (w)->scheduled = 0; \
    } while (0)
#define INIT_DELAYED_WORK(w, f) \
    do { \
        (w)->work.func = (f); \
        (w)->delay_ms = 0; \
    } while (0)
#define schedule_work(w)            (0)
#define schedule_delayed_work(w, d) (0)
#define queue_work(q, w)            (0)
#define queue_delayed_work(q, w, d) (0)
#define mod_delayed_work(q, w, d)   (0)
#define cancel_work_sync(w)         RTW89_NOOP()
#define cancel_delayed_work_sync(w) RTW89_NOOP()
#define flush_work(w)               RTW89_NOOP()
#define flush_workqueue(q)          RTW89_NOOP()
#define destroy_workqueue(q)        RTW89_NOOP()
#define alloc_workqueue(...)        ((struct workqueue_struct *)1)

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
unsigned char *skb_put(struct sk_buff *skb, unsigned int len);
static inline unsigned char *skb_put_zero(struct sk_buff *skb, unsigned int len)
{
    unsigned char *p = skb_put(skb, len);

    if (p)
        memset(p, 0, len);
    return p;
}
unsigned char *skb_push(struct sk_buff *skb, unsigned int len);
unsigned char *skb_pull(struct sk_buff *skb, unsigned int len);
void skb_reserve(struct sk_buff *skb, int len);
void skb_put_data(struct sk_buff *skb, const void *data, unsigned int len);
void skb_queue_head_init(struct sk_buff_head *list);
void skb_unlink(struct sk_buff *skb, struct sk_buff_head *list);
void skb_queue_head(struct sk_buff_head *list, struct sk_buff *skb);
void skb_queue_splice_tail_init(struct sk_buff_head *from, struct sk_buff_head *to);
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

/* ── 空实现：devm（没有 devm 资源管理） ─────────────────────── */
/*
   devm_* 直接转发到非 devm 版本；devm_ioremap 返回恒等 VA；
   devm_ioremap_resource 没有 resource tree，返回 NULL。当前 probe
   不走这些分支，别把返回 NULL 当成“资源已映射”。
*/
#define REGULATOR_SUPPLY(name, dev)     0
#define devm_kzalloc(dev, sz, g)        kzalloc(sz)
#define devm_kfree(dev, p)              kfree(p)
#define devm_ioremap(dev, addr, len)    ((void *)(uintptr_t)(addr))
#define devm_ioremap_resource(dev, res) NULL

/* ── 空实现：IRQ/tasklet/NAPI/netdev（polling，没有 IRQ） ─────── */
/*
   request_irq/devm_request_irq 返回 -1 表示“没有中断可用”；
   free/enable/disable 是配对 no-op。tasklet/NAPI/netif 都不跑，
   RX 由 net-poll 手动 poll；没有 RTNL 锁。

   注意：上游实际走的是 devm_request_threaded_irq()，它在 linux_rt.c
   里返回 0（未注册 handler）；这里的 -1 只给 legacy 分支用。
*/
#define devm_request_irq(...) (-1)
#define request_irq(...)      (-1)
#define free_irq(...)         RTW89_NOOP()
#define enable_irq(...)       RTW89_NOOP()
#define disable_irq(...)      RTW89_NOOP()
#define tasklet_init(...)     RTW89_NOOP()
#define tasklet_schedule(...) RTW89_NOOP()
#define tasklet_kill(...)     RTW89_NOOP()
#define napi_enable(...)      RTW89_NOOP()
#define napi_disable(...)     RTW89_NOOP()
#define napi_schedule(...)    RTW89_NOOP()
#define netif_napi_add(...)   RTW89_NOOP()
#define netif_napi_del(...)   RTW89_NOOP()
#define eth_hw_addr_set(...)  RTW89_NOOP()
#define SET_NETDEV_DEV(...)   RTW89_NOOP()
#define rtnl_lock()           RTW89_NOOP()
#define rtnl_unlock()         RTW89_NOOP()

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
#ifndef abs
#define abs(x) ((x) < 0 ? -(x) : (x))
#endif
#ifndef clamp
#define clamp(v, lo, hi) ((v) < (lo) ? (lo) : ((v) > (hi) ? (hi) : (v)))
#endif
#ifndef min
#define min(a, b) ((a) < (b) ? (a) : (b))
#define max(a, b) ((a) > (b) ? (a) : (b))
#endif
#define DMA_BIT_MASK(n)          ((n) == 64 ? ~0ULL : ((1ULL << (n)) - 1))
#define DIV_ROUND_DOWN_ULL(a, b) ((a) / (b))
#define BUILD_BUG_ON(c)          ((void)0)
#define READ_ONCE(x)             (*(volatile __typeof__(x) *)&(x))
#define WRITE_ONCE(x, v)         (*(volatile __typeof__(x) *)&(x) = (v))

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

#define round_jiffies_relative(j) (j)

static inline void ether_addr_copy(u8 *dst, const u8 *src)
{
    memcpy(dst, src, ETH_ALEN);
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

#endif /* RTW89_OS_H */
