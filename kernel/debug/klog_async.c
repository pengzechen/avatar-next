/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   kernel/debug/klog_async.c — 异步内核日志输出

   背景：klog_write() 原来整段持 spin_lock_irqsave 逐字符写 UART。R3 的
   IRQ-off trace 显示这是 x86/riscv 上最大的关中断区间（毫秒级）。

   现在：启动 klogd 内核线程后，klog_write 只把消息 memcpy 进环形缓冲
   （持 IRQ-off 几微秒），UART 输出由 klogd 完成（生产者不再被慢速串口拖住）。
   panic 路径和环形缓冲满时仍退回同步输出，保证崩溃现场不丢。

   ── 环里存"记录"，一次只写出整条记录（2026-12 修多核插花）────────────

   环里存的不是裸字节流，而是 [uint16 小端长度][负载] 的"记录"。klogd 每次
   只认领一整条记录，再交给 klog_write_direct() 持 g_klog_lock 一次写完。

   为什么必须这样：klogd 以前直接调 uart_putchar()、完全没碰过 klog 的输出锁,
   而环形缓冲满的时候生产者会持锁直写 —— 于是同时有两个 UART 写者, 转义序列
   按字符插花：

       [IN[FvOmm-]ru[Cn0]] kgueersnte ls/vtamrm/vedm

   日志量一大（LOG=debug 下 strace 每系统调用两行）环必然满, 这条回退路径几乎
   每条日志都会走到, 整段输出就不可读了。实测 1.txt: klogd 创建后第 65536+721
   字节处开始出现错行 —— 正好是 64 KiB 环被填满的那一刻。

   现在所有 UART 写者（klogd 与满环回退路径）都过 g_klog_lock, 且加锁粒度是
   "一整条记录", 所以一条日志不会被别的日志劈开。

   代价说明：klogd 写一条记录期间是关中断的（和原来生产者直写时一样长）。
   这是"多个写者"模型下无法回避的 —— 异步化真正省掉的是**生产者**的关中断,
   不是最后那一次 UART 传输本身。
*/

#include "klog.h"
#include "task/task.h"
#include "task/sched.h"
#include "spinlock.h"
#include "string.h"

extern void uart_putchar(char c);

#define KLOG_RING_SIZE 65536u /* 必须是 2 的幂 */
#define KLOG_RING_MASK (KLOG_RING_SIZE - 1u)
#define KLOG_REC_HDR   2u /* uint16 小端长度前缀 */

static uint8_t g_klog_ring[KLOG_RING_SIZE];
static volatile uint32_t g_klog_head; /* 生产者 */
static volatile uint32_t g_klog_tail; /* 消费者 */
static spinlock_t g_klog_ring_lock = SPINLOCK_INIT;
static bool g_klog_async_ready;
static task_t *g_klog_sleeper;

/*
   "环满过" 标记：用 uint32_t 而不是 bool —— riscv64 没有 1 字节的原子
   交换指令(amoswap.b 不存在)，bool 上的 __atomic_exchange_n 会变成对
   libatomic 的 __atomic_exchange_1 的调用，而内核不链 libatomic：
   riscv64 直接 link 失败(undefined reference to `__atomic_exchange_1`)。
*/
static uint32_t g_klog_overrun;

/*
   记录头可能跨环回绕点, 所以逐字节读写(两个字节而已, 不值得为它拆分支)。
   以下两个函数都要求调用者持有 g_klog_ring_lock（enqueue / klogd / panic
   flush 各自都在锁内或认领之后调用）。
*/
static void klog_ring_put16(uint32_t pos, uint16_t v)
{
    g_klog_ring[pos & KLOG_RING_MASK] = (uint8_t)(v & 0xffu);
    g_klog_ring[(pos + 1u) & KLOG_RING_MASK] = (uint8_t)((v >> 8) & 0xffu);
}

static uint16_t klog_ring_get16(uint32_t pos)
{
    uint16_t lo = g_klog_ring[pos & KLOG_RING_MASK];
    uint16_t hi = g_klog_ring[(pos + 1u) & KLOG_RING_MASK];

    return (uint16_t)(lo | (uint16_t)(hi << 8));
}

bool klog_async_enqueue(const char *buf, size_t len)
{
    if (!__atomic_load_n(&g_klog_async_ready, __ATOMIC_ACQUIRE) || !buf || len == 0)
        return false;

    /* 单条记录有上限：超长消息由 klog_write() 切成多条, 别在这里偷偷截断 */
    if (len > KLOG_ASYNC_REC_MAX)
        return false;

    uint64_t flags;
    spin_lock_irqsave(&g_klog_ring_lock, &flags);

    /*
       拿到锁后复查：panic flush 会在置位"异步关闭"之后再来抢这把锁。
       不复查的话，已经在等锁的生产者会在 flush 认领完范围之后又写进环形
       缓冲，那批字节就永远没人消费了。
    */
    if (!__atomic_load_n(&g_klog_async_ready, __ATOMIC_ACQUIRE)) {
        spin_unlock_irqrestore(&g_klog_ring_lock, flags);
        return false;
    }

    uint32_t used = g_klog_head - g_klog_tail;
    uint32_t need = (uint32_t)len + KLOG_REC_HDR;
    if (need > KLOG_RING_SIZE - used) {
        /*
           记一笔"环满过"：这条消息会由调用方持锁直写(UART 仍然是串行的,
           但顺序上会插到环里更早的记录前面)。klogd 把环排空后打一行提示,
           否则用户只会觉得"日志顺序有点怪"却不知道原因。
        */
        __atomic_store_n(&g_klog_overrun, 1u, __ATOMIC_RELAXED);
        spin_unlock_irqrestore(&g_klog_ring_lock, flags);
        return false; /* 满：退回同步输出 */
    }

    uint32_t pos = g_klog_head;
    klog_ring_put16(pos, (uint16_t)len);
    pos += KLOG_REC_HDR;
    for (size_t i = 0; i < len; i++)
        g_klog_ring[(pos + (uint32_t)i) & KLOG_RING_MASK] = (uint8_t)buf[i];
    g_klog_head = pos + (uint32_t)len;

    task_t *sleeper = g_klog_sleeper;
    g_klog_sleeper = NULL;

    spin_unlock_irqrestore(&g_klog_ring_lock, flags);

    if (sleeper)
        task_unblock(sleeper);
    return true;
}

/*
   klog_async_drain_one - 认领环里最老的一条记录, 持输出锁写到 UART

   返回写出的负载字节数；环空返回 0。

   加锁约束（死锁防线）：本函数先拿环锁、放掉, 再拿输出锁 —— 两把锁从不
   嵌套持有。klogd 每轮只认领一整条记录, 再整条写出, 所以一条日志不会被
   别的写者从中间劈开。

   调用者不得持有 g_klog_ring_lock。
*/
static uint32_t klog_async_drain_one(void)
{
    char rec[KLOG_ASYNC_REC_MAX];
    uint32_t len;
    uint64_t flags;

    spin_lock_irqsave(&g_klog_ring_lock, &flags);

    if (g_klog_head == g_klog_tail) {
        spin_unlock_irqrestore(&g_klog_ring_lock, flags);
        return 0;
    }

    /*
       长度头只由 enqueue 在环锁内写、写完整条记录才推进 head, 所以
       [tail, head) 里的记录一定是完整的。clamp 只是防栈越界的最后一道
       保险(真发生说明有人绕过 enqueue 写了裸字节), 推进 tail 仍按头里
       记录的原始长度, 免得环从此错位。
    */
    uint32_t rec_len = klog_ring_get16(g_klog_tail);

    len = (rec_len > KLOG_ASYNC_REC_MAX) ? KLOG_ASYNC_REC_MAX : rec_len;

    for (uint32_t i = 0; i < len; i++)
        rec[i] = (char)g_klog_ring[(g_klog_tail + KLOG_REC_HDR + i) & KLOG_RING_MASK];
    g_klog_tail += KLOG_REC_HDR + rec_len;

    spin_unlock_irqrestore(&g_klog_ring_lock, flags);

    /* 出环后整条一次写出：所有写者共用 g_klog_lock, 不会插花 */
    klog_write_direct(rec, len);
    return len;
}

/*
   klog_async_panic_flush - panic 时把已入环的日志同步刷出

   背景：klogd 是普通内核线程，进入 panic 后不会再被调度。如果崩溃前最后
   几条日志还躺在环形缓冲里，它们永远不会被打印出来 —— 而那段恰恰是最想
   看到的现场。这里在 klog_panic_begin() 里主动消费一次。

   并发处理：
     - 先关异步入口(ready=false)，并在 enqueue 拿锁后复查，保证之后不会再
       有生产者往环里写；
     - 尽力拿环形锁：拿到就独占认领 tail..head；拿不到说明有核正卡在临界区，
       直接按快照裸读。panic 下宁可重复输出，也不能丢日志；
     - 认领(把 tail 推到 head)之后释放锁再写 UART。此时生产者已被
       ready=false 挡住，klogd 看到 head==tail 也不会再消费，环内容不会被覆盖。

   注意这里按记录解析(跳过 2 字节长度头), 不能把裸字节直接喷到串口 ——
   长度头是二进制的, 打到终端上就是乱码。
*/
void klog_async_panic_flush(void)
{
    if (!__atomic_load_n(&g_klog_async_ready, __ATOMIC_ACQUIRE))
        return;

    __atomic_store_n(&g_klog_async_ready, false, __ATOMIC_RELEASE);

    uint64_t flags;
    bool locked = (spin_trylock_irqsave(&g_klog_ring_lock, &flags) == 0);

    uint32_t tail = g_klog_tail;
    uint32_t head = g_klog_head;
    g_klog_tail = head; /* 认领整个已入队范围(head 一定落在记录边界上) */

    if (locked)
        spin_unlock_irqrestore(&g_klog_ring_lock, flags);

    for (uint32_t pos = tail; pos != head;) {
        uint32_t len = klog_ring_get16(pos);

        pos += KLOG_REC_HDR;
        for (uint32_t i = 0; i < len && pos != head; i++, pos++)
            uart_putchar((char)g_klog_ring[pos & KLOG_RING_MASK]);
    }
}

static void klogd_fn(void *arg)
{
    (void)arg;

    for (;;) {
        /*
           有活就干：每次只认领一整条记录并整条写出。klogd 本身不再直接碰
           uart_putchar —— 否则它会绕开 g_klog_lock, 和满环回退路径插花。
        */
        if (klog_async_drain_one() != 0)
            continue;

        /*
           环排空的空档里报一次"刚才满过"。放在这里而不是在 enqueue 的
           满分支里, 是因为那条路可能在中断上下文、还拿着调用方的锁;
           而 klogd 这里是线程上下文、不持任何锁。_ONCE 保证一次启动只
           提示一行, 洪水般的日志不会把它刷成噪声。
        */
        if (__atomic_exchange_n(&g_klog_overrun, 0u, __ATOMIC_RELAXED))
            KLOG_WARN_ONCE("[klog] ring buffer was full: some records were written "
                           "directly to the UART and may appear out of order\n");

        uint64_t flags;
        spin_lock_irqsave(&g_klog_ring_lock, &flags);

        while (g_klog_head == g_klog_tail) {
            task_t *cur = task_current();
            g_klog_sleeper = cur;
            cur->state = TASK_BLOCKED;
            spin_unlock_irqrestore(&g_klog_ring_lock, flags);

            sched_schedule();

            spin_lock_irqsave(&g_klog_ring_lock, &flags);
        }

        spin_unlock_irqrestore(&g_klog_ring_lock, flags);
    }
}

void klog_async_start(void)
{
    if (__atomic_load_n(&g_klog_async_ready, __ATOMIC_ACQUIRE))
        return;

    /*
       在此之前（含本行自身的日志）仍然同步写，保证启动期不丢日志。
       klogd 用最低 RT 优先级（FIFO 1）：普通优先级下被唤醒要等 tick，
       日志输出和 wake_max 都会出现 ~10ms 的假延迟；FIFO 1 高于 NORMAL、
       低于所有真正的 RT worker，只在有日志时短暂抢占。
    */
    task_t *t = task_create_kernel_rt("klogd", klogd_fn, NULL, 1, CPU_AFFINITY_ANY);
    if (t)
        __atomic_store_n(&g_klog_async_ready, true, __ATOMIC_RELEASE);
}
