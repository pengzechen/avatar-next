/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   linux_compat.c — 剩余的 Linux 内核服务

   按子系统拆开之后，这里只剩不直接碰硬件的部分：

     - ktime / random；
     - kmemdup / ieee80211_alloc_hw / vzalloc；
     - 固件加载（/lib/firmware + fs_read）；
     - 被上游链接引用、但当前没有真实实现的空桩（BH/NAPI/completion/
       workqueue/debugfs）。

   PCI 见 compat_pci.c，DMA 见 compat_dma.c，skb 见 compat_skb.c。

   空实现分三类（与 README 的边角符号审计表一致）：
     1. 语义正确 no-op：没有 softirq/BH、没有 IRQ、没有 resource tree；
     2. 最小实现：completion/vzalloc；
     3. 语义不完整：wait_for_completion_timeout 用 WARN_ONCE 暴露。
*/

#include "rtw89_os.h"
#include "net/mac80211.h"

#include "driver/time.h"
#include "fs/fs_read.h"
#include "driver/irq.h"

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

/* ── firmware ─────────────────────────────────────────────────── */
struct module;

/*
   /lib/firmware/<name>。这里刻意不用 snprintf：wifi 内部不依赖 libc 的
   变参格式化入口，拼一个固定前缀的路径有界拼接就够了。
   路径放不下时返回 false，调用方按“没有这个固件”处理（和原来 snprintf
   截断后读不到文件等价）。
*/
static bool rt_fw_path(char *buf, size_t cap, const char *name)
{
    static const char prefix[] = "/lib/firmware/";
    size_t plen = sizeof(prefix) - 1;
    size_t nlen = strlen(name);

    if (plen + nlen + 1 > cap)
        return false;

    memcpy(buf, prefix, plen);
    memcpy(buf + plen, name, nlen + 1);
    return true;
}

static int rt_fw_read(const char *name, void *buf, size_t len, uint64_t off)
{
    char path[160];

    if (!rt_fw_path(path, sizeof(path), name))
        return -ENOENT;
    return fs_read_file_range(path, off, buf, len);
}

static uint64_t rt_fw_size(const char *name)
{
    char path[160];
    uint8_t tmp;
    uint64_t size = 0;

    if (!rt_fw_path(path, sizeof(path), name))
        return 0;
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
