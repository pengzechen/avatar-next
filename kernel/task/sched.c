/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   kernel/task/sched.c — 内核调度器(per-CPU 轮转 + RT 优先级类)

   设计：
     - 每核一个就绪队列(cpu_t::run_queue / rt_queue)，FIFO 顺序
     - 每核一个 idle 任务(cpu_t::idle_task)，队列为空时的回退任务, 永不入队
     - sched_schedule() 关中断保护调度决策和上下文切换
     - 跨核入队/唤醒持目标核 rq_lock；必要时立刻发 resched IPI

   调度语义(以 sched_schedule 为核心)：
     1. 关中断, 保存当前中断标志(flags)
     2. 若当前任务 state == RUNNING 且不是 idle, 则将其改为 READY 并入队尾
     3. 从队头取下一任务；队空则选 idle
     4. 若 next == prev, 则恢复 RUNNING 状态, 开中断, 返回(无切换)
     5. 将 next 设为 RUNNING, 更新本 CPU current_task
     6. arch_task_switch() — 切换上下文；此行 "返回" 时已是 prev 再次被调度
     7. arch_irq_restore(flags) — 恢复 prev 进入调度时的中断状态

   关于中断状态的正确性：
     - 若 prev 是被 timer ISR 抢占：flags = "关中断"；恢复后仍关,
       然后通过 ISR 的 eret/sret/iretq 还原到被中断前(开中断)的状态。
     - 若 prev 是主动 yield：flags = "开中断"；恢复后直接开中断。
     - 新任务(首次运行)：arch_task_switch 跳转到 task_trampoline,
       trampoline 调用 arch_irq_enable() 显式开中断。
*/

#include "task/sched.h"
#include "task/switch.h"
#include "task/cpu.h"
#include "klog.h"
#include "barrier.h"
#include "string.h"
#include "spinlock.h"
#include "assert.h"
#include "task/preempt.h"
#include "time/itimer.h"
#include "driver/time.h"
#include "rt/rt_latency.h"
#include "mm/mm_vm.h"
#include "exception.h"

#if ARCH_X86_64
#include "arch/x86_64/mmu.h"
#include "../../boot/x86_64/tss.h"

#define X86_MSR_IA32_FS_BASE 0xC0000100U

static inline void x86_write_msr(uint32_t msr, uint64_t value)
{
    uint32_t lo = (uint32_t)(value & 0xFFFFFFFFU);
    uint32_t hi = (uint32_t)(value >> 32);
    __asm__ volatile("wrmsr" ::"c"(msr), "a"(lo), "d"(hi));
}

static inline void x86_write_fs_base(uint64_t fs_base)
{
    x86_write_msr(X86_MSR_IA32_FS_BASE, fs_base);
}
#endif

/* ── Scheduler state ─────────────────────────────────────── *

   调度状态全部在 cpu_t 里, 本文件不持有全局队列：
     - run_queue / idle_task / need_resched 都从 cpu_current() 读取
     - current_task 是 per-CPU 状态, 不再维护全局镜像

   单核(g_num_cpus == 1)时关中断即可互斥本核 ISR；多核场景每个 CPU
   独立持有自己的就绪队列，跨核入队/唤醒必须持目标核的 rq_lock
   (见 sched_enqueue / sched_unblock)。
*/

/* ── RT 调度类辅助 ───────────────────────────────────────── */

/*
   RT throttling 默认值：1s 周期内 RT 最多跑 950ms（与 Linux
   sched_rt_runtime_us=950000 / sched_rt_period_us=1000000 同思路）。
*/
#define RT_THROTTLE_DEFAULT_PERIOD_NS  1000000000ULL
#define RT_THROTTLE_DEFAULT_RUNTIME_NS 950000000ULL

/* period == 0 / runtime == 0 / runtime >= period 都表示关闭。 */
static inline bool rt_throttle_enabled(const cpu_t *c)
{
    return c->rt_period_ns != 0 && c->rt_runtime_ns != 0 && c->rt_runtime_ns < c->rt_period_ns;
}

/*
   rt_throttle_account - 把“当前任务自上次记账以来消耗的 CPU 时间”
   记到本核的 RT 预算里（只统计 RT 类，含 PI 提升），并检查周期边界。

   在 sched_schedule() 入口（切换前）和 sched_tick() 里调用：
   - sched_schedule() 入口保证切走前把这段 RT 时间结清；
   - sched_tick() 保证长时间不切换的 RT 忙循环也能被及时压住。
*/
static void rt_throttle_account(cpu_t *c)
{
    uint64_t now = timer_get_ns();

    if (!rt_throttle_enabled(c)) {
        c->rt_throttled = false;
        return;
    }

    if (c->rt_account_ns == 0) {
        /* 第一次记账（或配置刚重置）：从当前时刻起算。 */
        c->rt_account_ns = now;
        c->rt_period_start_ns = now;
        return;
    }

    if (now - c->rt_period_start_ns >= c->rt_period_ns) {
        /* 周期滚动：不补跑多个周期，直接从现在重新开始；
           记账时间也跳到 now，避免把上个周期的欠账算进新周期。 */
        c->rt_period_start_ns = now;
        c->rt_time_ns = 0;
        c->rt_account_ns = now;
        if (c->rt_throttled) {
            c->rt_throttled = false;
            c->need_resched = true; /* 让被压住的 RT 重新参与调度 */
        }
    }

    task_t *cur = c->current_task;
    if (cur && task_sched_is_rt(cur)) {
        c->rt_time_ns += now - c->rt_account_ns;
        if (!c->rt_throttled && c->rt_time_ns >= c->rt_runtime_ns) {
            c->rt_throttled = true;
            c->rt_throttle_events++;
            c->need_resched = true; /* tick 之后立刻让出 */
        }
    }
    c->rt_account_ns = now;
}

void sched_rq_init(cpu_t *c)
{
    list_init(&c->run_queue);
    for (uint32_t p = 0; p < RT_PRIO_LEVELS; p++)
        list_init(&c->rt_queue[p]);
    for (uint32_t w = 0; w < (RT_PRIO_LEVELS + 63) / 64; w++)
        c->rt_bitmap[w] = 0;

    c->rt_period_ns = RT_THROTTLE_DEFAULT_PERIOD_NS;
    c->rt_runtime_ns = RT_THROTTLE_DEFAULT_RUNTIME_NS;
    c->rt_period_start_ns = 0;
    c->rt_time_ns = 0;
    c->rt_account_ns = 0;
    c->rt_throttle_events = 0;
    c->rt_throttled = false;
}

/*
   sched_rt_throttle_set - 配置每核 RT 带宽限制（测试/调试入口）

   调用者应在 RT 负载起来之前、任务上下文调用；这里直接重置所有核的
   记账。period == 0 / runtime == 0 / runtime >= period 表示关闭。
*/
void sched_rt_throttle_set(uint64_t period_ns, uint64_t runtime_ns)
{
    uint32_t n = g_num_cpus ? g_num_cpus : 1U;

    for (uint32_t i = 0; i < n && i < AVATAR_MAX_CPUS; i++) {
        cpu_t *c = &g_cpus[i];

        c->rt_period_ns = period_ns;
        c->rt_runtime_ns = runtime_ns;
        c->rt_period_start_ns = 0;
        c->rt_time_ns = 0;
        c->rt_account_ns = 0;
        c->rt_throttle_events = 0;
        c->rt_throttled = false;
    }
}

bool sched_rt_throttled(void)
{
    return cpu_current()->rt_throttled;
}

/* 有效 RT 优先级 = max(基础 RT 优先级, rt_mutex 继承优先级)。 */
static inline uint32_t rt_prio_of(const task_t *t)
{
    return task_effective_rt_prio(t);
}

static inline void rt_bitmap_set(cpu_t *c, uint32_t p)
{
    c->rt_bitmap[p / 64] |= (1ULL << (p % 64));
}

static inline void rt_bitmap_clear(cpu_t *c, uint32_t p)
{
    c->rt_bitmap[p / 64] &= ~(1ULL << (p % 64));
}

/* 最高非空 RT 优先级；没有返回 -1。RISC-V 上不用 __builtin_clzll（libgcc）。 */
static int rt_highest_prio(cpu_t *c)
{
    for (int w = (int)((RT_PRIO_LEVELS + 63) / 64) - 1; w >= 0; w--) {
        uint64_t x = c->rt_bitmap[w];
        if (!x)
            continue;
        int bit = 0;
        if (x & 0xFFFFFFFF00000000ULL) {
            x >>= 32;
            bit += 32;
        }
        if (x & 0xFFFF0000ULL) {
            x >>= 16;
            bit += 16;
        }
        if (x & 0xFF00ULL) {
            x >>= 8;
            bit += 8;
        }
        if (x & 0xF0ULL) {
            x >>= 4;
            bit += 4;
        }
        if (x & 0xCULL) {
            x >>= 2;
            bit += 2;
        }
        if (x & 0x2ULL)
            bit += 1;
        return w * 64 + bit;
    }
    return -1;
}

/* 持 rq_lock 调用：按调度类插入就绪队列。 */
static void rq_enqueue_locked(cpu_t *c, task_t *t)
{
    if (task_sched_is_rt(t)) {
        uint32_t p = rt_prio_of(t);
        /* 注意：不要把有效优先级写回 rt_priority —— 那是基础优先级，
           PI 提升期间写回会把临时值变成永久值。 */
        if (t->sched_policy == TASK_SCHED_RR && t->rt_slice == 0)
            t->rt_slice = TASK_RR_QUANTUM_TICKS;
        list_insert_last(&c->rt_queue[p], &t->run_node);
        rt_bitmap_set(c, p);
        return;
    }
    list_insert_last(&c->run_queue, &t->run_node);
}

/* 持 rq_lock 调用：从 NORMAL/RT 队列摘除。 */
static bool rq_remove_locked(cpu_t *c, task_t *t)
{
    if (list_contains(&c->run_queue, &t->run_node)) {
        list_delete(&c->run_queue, &t->run_node);
        return true;
    }
    if (task_sched_is_rt(t)) {
        uint32_t p = rt_prio_of(t);
        if (list_contains(&c->rt_queue[p], &t->run_node)) {
            list_delete(&c->rt_queue[p], &t->run_node);
            if (list_is_empty(&c->rt_queue[p]))
                rt_bitmap_clear(c, p);
            return true;
        }
        /* policy 在排队期间被改过的兜底（当前不开放运行时改策略）。 */
        for (uint32_t q = TASK_RT_PRIO_MIN; q <= TASK_RT_PRIO_MAX; q++) {
            if (!list_contains(&c->rt_queue[q], &t->run_node))
                continue;
            list_delete(&c->rt_queue[q], &t->run_node);
            if (list_is_empty(&c->rt_queue[q]))
                rt_bitmap_clear(c, q);
            return true;
        }
    }
    return false;
}

static task_t *rq_node_to_task(cpu_t *c, list_node_t *node)
{
    extern task_t g_task_pool[];
    task_t *task = container_of(node, task_t, run_node);
    if (task < g_task_pool || task >= g_task_pool + TASK_MAX) {
        KLOG_ERROR("[sched] CORRUPT runqueue on cpu%u: node=%p -> task=%p (out of pool) - skipped\n", c->cpu_id,
                   (void *)node, (void *)task);
        return NULL;
    }
    return task;
}

/*
   入队后是否需要立刻抢占目标核。
   - 远端：沿用旧行为，总发 resched IPI（唤醒延迟不依赖 tick）；
   - 本核：只有更高优先级的 RT 任务（或当前是 idle）才置 need_resched。

   本核只置标志还不够：need_resched 只在 trap 返回点 / syscall 返回边界
   被消费。正在跑纯计算循环的 NORMAL 内核线程没有任何返回点，只能等
   下一次 timer tick（最长一个 tick，默认 10ms；RT_DEMO 在 100Hz 下实测平均 9.9ms）。所以本核在
   "真实任务被更高优先级 RT 抢占"时再补一个 self-IPI：中断入口本身
   就是 trap，它的返回路径会立刻消费 need_resched，把抢占延迟压到
   µs 级（见 docs/realtime/RT_DEMO_RESULTS.md）。

   注意：
   - idle/boot 上下文不发：idle 不在就绪队列里，它自己的 trap/yield
     路径会消费标志；boot 阶段发 IPI 还会提前打断内核初始化。
   - 中断上下文里不发：本轮 ISR 的返回路径一定会消费 need_resched，
     再发一个 IPI 只是多一次嵌套中断。
   - 本核是用户进程时仍然发：用户态需要立即被打断；如果它正在
     syscall 内核侧，trap_preempt_kernel_side() 会拒绝在这里切换，
     延迟到 syscall 返回边界，代价只是多一次中断。
*/
static void sched_kick_after_enqueue(cpu_t *c, task_t *t)
{
    if (c->cpu_id != get_current_cpu_id()) {
        sched_resched_cpu(c->cpu_id);
        return;
    }

    task_t *cur = c->current_task;
    if (!cur || cur == c->idle_task) {
        c->need_resched = true;
        return;
    }
    if (!task_sched_is_rt(t))
        return; /* NORMAL 任务不打断 NORMAL/RT；等 tick 或返回边界 */
    if (task_sched_is_rt(cur) && task_effective_rt_prio(t) <= task_effective_rt_prio(cur))
        return;

    c->need_resched = true;

    if (!in_irq_context())
        cpu_send_ipi(c->cpu_id);
}

/*
   sched_set_pi_boost — rt_mutex 优先级继承的调度侧入口

   prio == 0 表示清除继承。调用者不得持有 rq_lock。
   如果任务当前 READY 且不在 CPU 上，它已经在某个 RT/NORMAL 队列里，
   必须在同一把 rq_lock 下先摘除、改优先级、再按新类/新优先级入队；
   否则 rq_remove 会按新优先级去旧队列里找，找不到就泄漏一个节点。
   RUNNING / BLOCKED 的任务不需要搬队列：后者下次 sched_unblock 时会按
   新优先级入队。
*/
void sched_set_pi_boost(task_t *t, uint8_t prio)
{
    if (!t)
        return;
    if (prio > TASK_RT_PRIO_MAX)
        prio = TASK_RT_PRIO_MAX;

    uint32_t n = g_num_cpus ? g_num_cpus : 1U;
    uint32_t target = (t->cpu_affinity < n) ? t->cpu_affinity : 0U;
    cpu_t *tc = &g_cpus[target];
    uint64_t flags;
    bool requeued = false;

    spin_lock_irqsave(&tc->rq_lock, &flags);
    if (t->pi_priority == prio) {
        spin_unlock_irqrestore(&tc->rq_lock, flags);
        return;
    }

    if (t->state == TASK_READY && !t->on_cpu)
        requeued = rq_remove_locked(tc, t);
    t->pi_priority = prio;
    if (requeued)
        rq_enqueue_locked(tc, t);
    spin_unlock_irqrestore(&tc->rq_lock, flags);

    if (requeued)
        sched_kick_after_enqueue(tc, t);
}

/* ── sched_init ──────────────────────────────────────────── */

void sched_init(task_t *idle_task)
{
    /* run_queue 已由 cpu_init_bsp() 初始化为空链表, 这里只装 idle。 */
    cpu_t *c = cpu_current();
    c->idle_task = idle_task;
    c->current_task = idle_task;
    idle_task->on_cpu = true;
}

/* ── 跨核 resched ────────────────────────────────────────── */

/*
   sched_resched_cpu — 让目标核立刻重新调度

   只置标志 + 发 IPI, 不直接操作目标核的队列：真正的切换由目标核在
   「中断返回路径」或「vCPU 主循环顶部」完成。目标正在跑 guest 时,
   IPI 会被硬件路由成一次 VM-exit / HS trap, VMM 退出后自然回到
   sched_check_and_yield()。

   这是「一颗核让另一颗核上的 vCPU 任务停下来」的唯一正确姿势 ——
   不要从远端直接改 task->state 或调用 task_exit()。
*/
void sched_resched_cpu(uint32_t cpu_id)
{
    cpu_t *c;

    if (cpu_id >= g_num_cpus || cpu_id >= AVATAR_MAX_CPUS)
        return;

    c = &g_cpus[cpu_id];
    if (!c->online)
        return;

    c->need_resched = true;
    smp_wmb(); /* 标志必须先于 IPI 对目标核可见 */

    if (cpu_id != get_current_cpu_id())
        cpu_send_ipi(cpu_id);
}

void task_kick(task_t *task)
{
    if (!task || task->state != TASK_RUNNING)
        return;
    if (task->cpu_affinity >= g_num_cpus)
        return;
    sched_resched_cpu(task->cpu_affinity);
}

/* ── sched_enqueue ───────────────────────────────────────── */

/* SMP 分发计数器：atomic round-robin，CPU_AFFINITY_ANY 的任务按它摊核。 */
static uint32_t g_rr_counter;

/*
   按执行类选初始 CPU：只用于 fork/clone 创建时给子任务定亲和性，
   不参与运行中任务的迁移。
*/
uint32_t sched_pick_class_cpu(uint32_t exec_class)
{
#if defined(PLATFORM_K3)
    uint32_t n = g_num_cpus ? g_num_cpus : 1U;
    uint32_t lo, hi;

    if (exec_class == 1U) {
        lo = 8U;
        hi = (n < 16U) ? n : 16U;
    } else {
        /* 默认类固定落 X100：A100 只留给 AI 类任务 */
        lo = 0U;
        hi = (n < 8U) ? n : 8U;
    }

    if (lo >= hi)
        return CPU_AFFINITY_ANY;

    static uint32_t class_rr[2];

    return lo + (__atomic_fetch_add(&class_rr[exec_class & 1U], 1U, __ATOMIC_RELAXED) % (hi - lo));
#else
    (void)exec_class;
    return CPU_AFFINITY_ANY;
#endif
}

void sched_enqueue(task_t *task)
{
    /*
       防御：正在运行的任务不在任何队列里, 把它再挂进队列会让它被两个核
       同时执行(任务栈/状态互相踩)。合法的调用者只会入队 READY 任务
       —— 走到这里说明有人破坏了「谁在哪」的不变量, 宁可漏入队
       (任务下次被唤醒时还会再试)也不要写坏运行队列。
    */
    if (task->state == TASK_RUNNING) {
        KLOG_ERROR("[sched] refusing to enqueue RUNNING task '%s' id=%u (affinity=%u)\n", task->name, task->id,
                   task->cpu_affinity);
        return;
    }

    uint32_t n = g_num_cpus ? g_num_cpus : 1U;
    uint32_t target;
    if (n == 1U) {
        target = 0U;
        task->cpu_affinity = 0U;
    } else if (task->cpu_affinity == CPU_AFFINITY_ANY) {
        target = __atomic_fetch_add(&g_rr_counter, 1U, __ATOMIC_RELAXED) % n;
        task->cpu_affinity = target;
    } else if (task->cpu_affinity >= n) {
        target = 0U;
        task->cpu_affinity = target;
    } else {
        target = task->cpu_affinity;
    }

    cpu_t *tc = &g_cpus[target];
    list_node_init(&task->run_node);

    if (n == 1U) {
        /*
           中断上下文里绝不要调 arch_irq_save()/arch_irq_restore()。
           那一对是用「整字写回 sstatus」实现关/开中断的；在 ISR 里写回
           sstatus 会破坏它的状态, 实测症状是 S 模式中断从此不再投递 ——
           定时器停摆, 串口无响应, 被唤醒的任务再也跑不起来。

           设备 ISR 里唤醒任务是常规操作(收包中断叫醒 net-poll 就是),
           而中断本来就是关的, 直接插队列即可, 不需要再动 sstatus。
        */
        if (in_irq_context()) {
            rq_enqueue_locked(tc, task);
            sched_kick_after_enqueue(tc, task);
            return;
        }

        uint64_t flags = arch_irq_save();
        rq_enqueue_locked(tc, task);
        arch_irq_restore(flags);
        sched_kick_after_enqueue(tc, task);
        return;
    }

    /*
       跨核入队：持目标核 rq_lock。

       中断上下文里不要用 spin_lock_irqsave：RISC-V 的 arch_irq_save/
       restore 是整字写 sstatus, 在 ISR 里写回会破坏中断状态(见本函数
       单核分支的注释)。中断本来就已经关了, 用裸 spin_lock 即可。
    */
    uint64_t flags;
    bool irq_ctx = in_irq_context();
    if (irq_ctx)
        spin_lock(&tc->rq_lock);
    else
        spin_lock_irqsave(&tc->rq_lock, &flags);
    rq_enqueue_locked(tc, task);
    if (irq_ctx)
        spin_unlock(&tc->rq_lock);
    else
        spin_unlock_irqrestore(&tc->rq_lock, flags);

    /*
       远端入队后立刻 kick；本核只在更高优先级 RT 任务入队时置
       need_resched。没有这一步, 任务要等目标核下一次 timer tick
       (最长一个 tick，默认 10ms)才被看到；对 vCPU/RT 的唤醒来说这个延迟不可接受。
    */
    sched_kick_after_enqueue(tc, task);
}

/* ── sched_unblock ───────────────────────────────────────── */

/*
   sched_unblock — 唤醒 BLOCKED 任务, 且保证「同一任务不会同时在跑又在队列」

   旧实现是 `state = READY; sched_enqueue()`。SMP 下有一个真实窗口：
   目标任务在另一颗核上刚置了 BLOCKED, 还没执行到 sched_schedule 的切出点；
   此时唤醒方把它入队, 第三颗核就可能把它挑走 —— 同一个任务被两颗核执行。

   现在的规则：
     - on_cpu == true  → 只置 READY + wake_pending, 由它自己的调度器在切出
                         的那一刻补入队列；
     - on_cpu == false → 直接入队；
     - 入队到远端核时发 resched IPI。

   调用方必须保证目标任务确实在等待(例如已挂在 wait queue 上), 否则
   state 检查会让这次唤醒变成 no-op。
*/
void sched_unblock(task_t *task)
{
    uint32_t n, target;
    cpu_t *tc;
    uint64_t flags;
    bool enqueued = false;

    if (!task)
        return;

    n = g_num_cpus ? g_num_cpus : 1U;
    target = (task->cpu_affinity < n) ? task->cpu_affinity : 0U;
    tc = &g_cpus[target];

    bool irq_ctx = in_irq_context();

    if (irq_ctx) {
        /* 中断上下文：本核 IRQ 已关, 不能动 sstatus */
        spin_lock(&tc->rq_lock);
    } else if (n == 1U) {
        flags = arch_irq_save();
    } else {
        spin_lock_irqsave(&tc->rq_lock, &flags);
    }

    if (task->state != TASK_BLOCKED) {
        if (irq_ctx)
            spin_unlock(&tc->rq_lock);
        else if (n == 1U)
            arch_irq_restore(flags);
        else
            spin_unlock_irqrestore(&tc->rq_lock, flags);
        return;
    }

    rt_latency_wake(task); /* 记录 wake→run 的起点 */
    task->state = TASK_READY;
    if (task->on_cpu) {
        /* 还在目标核上：切出时由 sched_schedule() 补入队列 */
        task->wake_pending = true;
    } else {
        rq_enqueue_locked(tc, task);
        enqueued = true;
    }

    if (irq_ctx)
        spin_unlock(&tc->rq_lock);
    else if (n == 1U)
        arch_irq_restore(flags);
    else
        spin_unlock_irqrestore(&tc->rq_lock, flags);

    if (enqueued)
        sched_kick_after_enqueue(tc, task);
}

/* ── sched_dequeue ───────────────────────────────────────── */

void sched_dequeue(task_t *task)
{
    /* 任务以其 cpu_affinity 为准处于某核 rq。先查 affinity 对应核,
       找不到再退一步遍历所有核(防 affinity 字段与实际不一致)。
    */
    uint32_t n = g_num_cpus ? g_num_cpus : 1U;
    if (n == 1U) {
        cpu_t *tc = &g_cpus[0];
        uint64_t flags = arch_irq_save();
        rq_remove_locked(tc, task);
        arch_irq_restore(flags);
        return;
    }

    if (task->cpu_affinity < n) {
        cpu_t *tc = &g_cpus[task->cpu_affinity];
        uint64_t flags;
        spin_lock_irqsave(&tc->rq_lock, &flags);
        if (rq_remove_locked(tc, task)) {
            spin_unlock_irqrestore(&tc->rq_lock, flags);
            return;
        }
        spin_unlock_irqrestore(&tc->rq_lock, flags);
    }
    for (uint32_t i = 0; i < n; i++) {
        cpu_t *tc = &g_cpus[i];
        uint64_t flags;
        spin_lock_irqsave(&tc->rq_lock, &flags);
        if (rq_remove_locked(tc, task)) {
            spin_unlock_irqrestore(&tc->rq_lock, flags);
            return;
        }
        spin_unlock_irqrestore(&tc->rq_lock, flags);
    }
}

/*
   kill_task_on_cpu - 在指定核的 rq_lock 下发现并终结 task

   返回 true 表示找到了它的调度上下文（正在该核运行，或在该核就绪队列里）。
*/
static bool kill_task_on_cpu(uint32_t cpu_id, task_t *task)
{
    cpu_t *c = &g_cpus[cpu_id];
    uint64_t flags;

    spin_lock_irqsave(&c->rq_lock, &flags);
    bool running = (c->current_task == task);
    bool queued = rq_remove_locked(c, task);
    if (running || queued) {
        task->state = TASK_DEAD;
        spin_unlock_irqrestore(&c->rq_lock, flags);
        if (running)
            sched_resched_cpu(cpu_id);
        return true;
    }
    spin_unlock_irqrestore(&c->rq_lock, flags);
    return false;
}

/*
   sched_kill_task - 从远端把一个任务标成 DEAD 并移出调度队列

   exit_group 终止兄弟线程时用。不能只写 state = DEAD 再 sched_dequeue：
   目标任务可能正在自己的 sched_schedule() 里，后者会在 rq_lock 下把
   state 从 DEAD 覆盖回 READY/RUNNING，任务就活下来了（LTP exit_group01
   的偶发失败：父进程已 wait 到 group leader，但某个兄弟线程还在跑）。

   这里持目标核的 rq_lock 完成「摘链 + 置 DEAD」，和目标任务的
   sched_schedule()/sched_unblock() 对 state 的写入串行化。正在目标核上
   运行的任务还会收到一次 resched IPI，尽快在 trap 返回/调度点停下。

   只管停止任务，不负责回收 pgd/内核栈 —— 回收仍走 task_exit 的
   switch_done 路径（见 docs/bugfix/SMP_TASK_EXIT_STACK_REUSE.md）。
*/
void sched_kill_task(task_t *task)
{
    if (!task || task->state == TASK_ALLOCATING)
        return;

    uint32_t n = g_num_cpus ? g_num_cpus : 1U;
    uint32_t hint = (task->cpu_affinity < n) ? task->cpu_affinity : 0U;

    /* 先按 affinity 找。入队时 CPU_AFFINITY_ANY 已经被固定成实际 CPU。 */
    if (kill_task_on_cpu(hint, task))
        return;

    /* 兜底：affinity 可能刚被 task_set_cpu_affinity 改过，扫一遍所有核。 */
    for (uint32_t i = 0; i < n; i++) {
        if (i == hint)
            continue;
        if (kill_task_on_cpu(i, task))
            return;
    }

    /*
       不在 current_task、也不在任何就绪队列上：多半是 BLOCKED。用和
       sched_unblock() 相同的锁（目标核 rq_lock）写 DEAD，防止并发唤醒把
       state 覆盖成 READY。
    */
    cpu_t *c = &g_cpus[hint];
    uint64_t flags;
    spin_lock_irqsave(&c->rq_lock, &flags);
    task->state = TASK_DEAD;
    spin_unlock_irqrestore(&c->rq_lock, flags);
}

/* ── 内部：选择下一个任务 ─────────────────────────────────── */

static task_t *pick_next(cpu_t *c)
{
    /*
       1. 最高优先级的 RT 队列（本周期 RT 预算已用完时整类跳过，
       让 NORMAL / idle 拿到 CPU；任务仍留在队列里，下个周期再跑）。
    */
    int p = c->rt_throttled ? -1 : rt_highest_prio(c);
    if (p >= 0) {
        list_node_t *node = list_delete_first(&c->rt_queue[p]);
        if (list_is_empty(&c->rt_queue[p]))
            rt_bitmap_clear(c, (uint32_t)p);
        task_t *task = rq_node_to_task(c, node);
        return task ? task : c->idle_task;
    }

    /* 2. NORMAL 轮转队列 */
    list_node_t *node = list_delete_first(&c->run_queue);
    if (node) {
        task_t *task = rq_node_to_task(c, node);
        return task ? task : c->idle_task;
    }
    return c->idle_task; /* 队列为空, 回退到本核 idle */
}

/* ── sched_schedule ──────────────────────────────────────── */

void sched_schedule(void)
{
    assert_always(!in_irq_context());

    /* 关中断, 保存当前中断标志 */
    uint64_t flags = arch_irq_save();

    /* 缓存本核指针：irq_save 之后 cpu 不会变, 避免重复读 per-CPU 寄存器。 */
    cpu_t *c = cpu_current();

    /* 先把当前任务这段 RT 时间结账，throttle 状态决定这一轮能否选 RT。 */
    rt_throttle_account(c);

    /* prev 一律从 per-CPU 的 c->current_task 取。 */
    task_t *prev = c->current_task;

    /* 持本核 rq_lock 期间操作 run_queue。外层已 arch_irq_save 关本核 IRQ,
       这里用不带 irqsave 的 spin_lock —— 中断状态由外层管理, 不能用
       spin_unlock_irqrestore 提前把 IRQ 打开。
       跨核 sched_enqueue 持的是同一把锁, 所以 list 操作原子。
       (以前这里要把 spinlock_noirq_t* 强转成 spinlock_t* 才能用 raw 变体；
        锁类型收敛后不需要了。)
    */
    bool use_rq_lock = (g_num_cpus > 1U);
    if (use_rq_lock)
        spin_lock(&c->rq_lock);

    /* 若当前任务仍在运行且不是 idle, 则按调度类重新入队 */
    if (prev->state == TASK_RUNNING && prev != c->idle_task) {
        prev->state = TASK_READY;
        rq_enqueue_locked(c, prev);
    }

    task_t *next = pick_next(c);
    bool migrated = false;

    /*
       防御 exit_group：sched_kill_task() 会在目标核 rq_lock 下把 state
       置成 DEAD。如果被标 DEAD 的任务恰好又被 pick_next 选回来，绝不能
       走下面的"无需切换"分支把它写回 RUNNING —— 那会让兄弟线程继续跑，
       正是 LTP exit_group01 的偶发失败。强制切到 idle。
    */
    if (next->state == TASK_DEAD && next != c->idle_task)
        next = c->idle_task;

    /*
       切出 prev 之前收口「on_cpu 期间被唤醒」的窗口。

       waker 看到 on_cpu=true 时只置 wake_pending, 不会入队(否则任务会
       被第二颗核抢走)。这里在 rq_lock 下把 on_cpu 清掉, 并兑现那次唤醒。
       之后 waker 再看到的就是 on_cpu=false, 会直接入队 —— 两边持同一把
       锁, 不存在「清了 on_cpu 但没人入队」的缝隙。
    */
    if (next != prev) {
        prev->on_cpu = false;
        if (prev->wake_pending) {
            prev->wake_pending = false;
            /*
               DEAD 任务不能被这次"补入队"复活：waker 可能在 exit_group
               标 DEAD 之前就看到了 on_cpu=true 并留下 wake_pending。
            */
            if (prev->state != TASK_DEAD) {
                prev->state = TASK_READY;
                rq_enqueue_locked(c, prev);
                /*
                   这次唤醒是在 prev 还 on_cpu 时发生的, waker 没有发 IPI
                   (`sched_unblock` 的 enqueued=false 分支)。现在 prev 已经
                   入队, 但接下来要切到的可能是 idle —— 不置 need_resched 的话
                   idle 会直接 wfi/hlt, 任务要等下一次 tick 才被看到；tick 若
                   异常就是永久睡死。本核自己入队, 不需要 IPI。
                */
                c->need_resched = true;
            }
        }

        /* state/on_cpu 也在同一把锁下发布, 避免 waker 看到中间态 */
        next->state = TASK_RUNNING;
        next->on_cpu = true;
        /*
           迁移判定：任务上次在另一颗 CPU 上运行。首次运行不算迁移；
           任务在 enqueue 后由 task_set_cpu_affinity 改核时，这里会记一次。
        */
        migrated = (next->last_run_cpu != (uint32_t)-1 && next->last_run_cpu != c->cpu_id);
        next->last_run_cpu = c->cpu_id;
        /*
           任务每次被切入时清掉上一次切出的完成标记。退出路径的
           switch_done 只在任务真正下 CPU 后由 arch_task_switch 置 1，
           所以不能残留上一轮的 1。
        */
        next->switch_done = 0;
    } else {
        /*
           无需切换时也要在 rq_lock 内恢复 RUNNING：sched_kill_task() 用
           同一把锁串行化 state 写入；放到锁外会留下「锁内判完、锁外写回
           RUNNING」的窗口，把刚标 DEAD 的任务复活。
        */
        prev->state = TASK_RUNNING;
    }

    if (use_rq_lock)
        spin_unlock(&c->rq_lock);

    if (next != prev)
        rt_latency_run(next, timer_get_ns());

    /* 无需切换(唯一任务或队空只有 idle) */
    if (next == prev) {
        arch_irq_restore(flags);
        return;
    }

    barrier_compiler();     /* 确保 state 在 current_task 之前完成 */
    c->current_task = next; /* per-CPU 主存储 */
    rt_latency_switch(c->cpu_id, migrated);
    barrier_compiler(); /* 确保 current_task 在 arch_task_switch 之前完成 */

#if ARCH_X86_64
    /* x86_64：通过 CR3 切换页表
       - 用户任务：切换到用户页表(已包含内核高半区映射)
       - 内核任务：切换回内核页表
    */
    if (next->is_user_process && next->mm->pgd != 0) {
        /* 切换到用户页表 */
        write_cr3((uint64_t)next->mm->pgd);

        /* 更新 TSS.RSP0 为当前任务的内核栈顶 */
        uint64_t kernel_stack_top = (uint64_t)next->stack_base + TASK_STACK_SIZE;
        x86_tss_set_rsp0(kernel_stack_top);

        /* 恢复该用户任务的 TLS 基址(fs:offset) */
        x86_write_fs_base(next->fs_base);

    } else if (!next->is_user_process && prev->is_user_process) {
        /* 从用户任务切换到内核任务：恢复内核页表 */
        write_cr3(mm_vm_kernel_root_phys());
    }
    /* 用户→用户切换, 已在上面处理；内核→内核切换, 页表不变 */
#endif

    /*
       切换上下文。
       对 prev：保存被调用者寄存器 + SP 到 prev->sp, 然后跳走。
       当 prev 再次被调度时, arch_task_switch 从这里"返回"。
       此时 flags 在 prev 的栈帧中, 中断仍关闭。

       同时切换页表(如果任务有独立页表)。
    */
    uintptr_t switch_sp = next->sp;

    /* 注意：之前 AArch64 使用 sp=-1 标记切换到 idle, 但这导致
       .Lswitch_to_idle 没有设置栈指针, 造成潜在的栈溢出问题。
       现在所有架构统一：idle 有专用栈, 正常返回即可。
    */

    /* 页表参数由架构决定(RISC-V 的首次用户进入/内核任务特例在 arch 实现里) */
    uint64_t **prev_pgd_save = arch_sched_prev_pgd_slot(prev);
    uint64_t *next_pgd_for_switch = arch_sched_next_pgd(next);
#if ARCH_RISCV64
    /*
       向量上下文必须在切栈之前处理：save 读的是当前硬件里的 v0–v31，
       load 之后到 arch_task_switch 之间内核不执行任何向量指令。
       本核此时已关中断，不会被嵌套切换打断。
    */
    riscv_vec_switch(prev, next);
#endif
    arch_task_switch(&prev->sp, switch_sp, prev_pgd_save, next_pgd_for_switch, &prev->switch_done);

    /* prev 被恢复后恢复其中断状态 */
    arch_irq_restore(flags);
}

/* ── sched_tick ──────────────────────────────────────────── */

void sched_tick(void)
{
    /*
       由 timer ISR 调用。
       只设置需要重调度的标志, 实际切换在异常返回前进行。
       这样可以避免在 IRQ 处理程序中直接切换上下文。

       抢占语义按调度类区分：
         - NORMAL / idle：tick 触发轮转；
         - FIFO：tick 不抢占（只有更高优先级 RT 入队/阻塞事件才切）；
         - RR：时间片用完才置 need_resched。
    */
    cpu_t *c = cpu_current();
    task_t *cur = c->current_task;

    rt_latency_tick(c->cpu_id, timer_get_ns());

    /*
       RT 带宽记账：RT 忙循环不会主动让出，必须靠 tick 在预算耗尽时
       置 need_resched，trap 返回路径才会把它换下去。
    */
    rt_throttle_account(c);
    if (c->rt_throttled && cur && task_sched_is_rt(cur))
        c->need_resched = true;

    if (!cur || cur == c->idle_task) {
        c->need_resched = true;
    } else if (cur->pi_priority != 0 || cur->sched_policy == TASK_SCHED_FIFO) {
        /* 被 PI 提升的持有者按 FIFO 对待：tick 不能让中等优先级任务
           抢走它，否则优先级继承白做了。 */
    } else if (cur->sched_policy == TASK_SCHED_RR) {
        if (cur->rt_slice > 0)
            cur->rt_slice--;
        if (cur->rt_slice == 0)
            c->need_resched = true;
    } else {
        c->need_resched = true;
    }

    /*
       idle 记账。挂在 tick 上而不是各个 idle 循环里：g_tick_cb 每个核都会调,
       一处就覆盖了 task_idle_loop 和三个架构各自的次级核 idle 循环。
       /proc/uptime 的第二列靠它, 否则永远是 0(top/vmstat 会当成"从不空闲")。
    */
    if (c->current_task && c->current_task == c->idle_task)
        c->idle_ticks++;

    /*
       每任务的 ITIMER_REAL 到期检查也挂在这个 tick 上(周期由 timer.tick_ms
       配置, 默认 10ms)。放在这里而不是另开一个回调：g_tick_cb 只有一个,
       直接接在 sched_tick 后面即可。注意 sched_tick 是 per-CPU 回调，
       多核下 itimer_tick 会被每个核各调一次(限制见 kernel/time/itimer.c)。
    */
    itimer_tick();
}

/* ── sched_check_and_yield ─────────────────────────────────── */

/*
   由异常返回路径、AP idle 循环和 vCPU 主循环调用, 检查是否需要重新调度。
   如果需要, 执行任务切换。
   返回 true 表示发生了切换, false 表示没有。
*/
bool sched_check_and_yield(void)
{
    cpu_t *c = cpu_current();
    if (!c->current_task) {
        return false;
    }
    /*
       注意：不再限制仅用户进程可被抢占。idle 任务(is_user_process=false)
       也需要被 timer 抢占, 以便在就绪队列中出现任务时立即切换。
       若 pick_next() 返回 idle 自身, sched_schedule() 会跳过切换。
    */

    if (c->need_resched) {
        if (in_irq_context())
            return false;
        c->need_resched = false;
        sched_schedule();
        return true;
    }
    return false;
}

/*
   trap_preempt_kernel_side - 从【内核态】陷入时的抢占判断

   三个架构共用。用户进程的内核侧(syscall / 缺页处理, 跑在它自己的内核栈上)
   不在这里切换：那会让任意 syscall 代码点被交错执行, 产生大面积数据竞争；
   它的抢占推迟到 syscall 返回边界。内核线程(含 idle)没有这个问题, 可以在
   这里被 timer 抢占 —— 否则纯内核态的循环会独占 CPU。

   preemptible() 内含 irq_depth == 0 判断, 嵌套中断里不会误切。
*/
static bool trap_preempt_kernel_side(void)
{
    cpu_t *c = cpu_current();
    task_t *cur = c->current_task;

    if (cur && cur->is_user_process)
        return false;
    if (!cur || !c->need_resched || !preemptible() || cur->preempt_schedule_depth != 0)
        return false;

    c->need_resched = false;
    /*
       重入深度记在任务上：sched_schedule() 可能把本任务切走，这个 -- 要等
       它再次被调度回来才执行。放 cpu_t 里会被"走了就再也不回来"的任务
       (典型是已置 DEAD 的退出任务)永久占住，整颗核从此拒绝 trap 抢占。
    */
    cur->preempt_schedule_depth++;
    sched_schedule();
    cur->preempt_schedule_depth--;
    return true;
}

/*
   sched_check_and_yield_from_trap - trap 返回前的调度检查

   三个架构的异常/中断返回路径都只调这一个函数, 所以这里就是【每个架构唯一的
   timer 抢占点】。frame_ptr 用来判断这次 trap 来自用户态还是内核态：

     AArch64   spsr[3:0] == 0 (EL0t)   → 用户态；!= 0 (EL1h) → 内核态
     x86_64    CS.RPL     == 3        → 用户态
     RISC-V    sstatus.SPP == 0       → 用户态

   来自用户态时直接 sched_check_and_yield()：被中断的是用户代码, 异常现场已
   完整保存在 trap frame 里, 在它自己的内核栈上切换没有任何副作用。

   注意：调用本函数时 handle_exception 已经做过 irq_depth--, 因此
   sched_schedule() 开头的 assert_always(!in_irq_context()) 不会触发。
*/
bool sched_check_and_yield_from_trap(void *frame_ptr)
{
    if (frame_ptr && !arch_trap_frame_from_user(frame_ptr))
        return trap_preempt_kernel_side();

    /* 来自用户态：异常现场完整保存在 trap frame 里, 直接调度即可 */
    return sched_check_and_yield();
}
