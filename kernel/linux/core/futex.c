/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   futex.c - 简易 futex 实现(fixed-size 表, 无哈希)

   仅支持 FUTEX_WAIT / FUTEX_WAKE 基本语义, 足以让 musl pthread mutex / cond 工作。
   派生自 kernel/linux/syscall.c, 作为大重构的第一步抽出。
*/
#include "linux/core/futex.h"
#include "linux/syscall_internal.h"
#include "task/task.h"
#include "task/sched.h"
#include "task/switch.h"
#include "spinlock.h"
#include "arch.h"
#include "driver/time.h"

#define FUTEX_TABLE_SIZE 64

static struct {
    uintptr_t uaddr; /* 用户虚拟地址 (0 = 空闲) */
    task_t *waiter;  /* 等待该地址的任务 */
} g_futex_table[FUTEX_TABLE_SIZE];

/*
   保护上面这张全局表。
   以前只用 arch_irq_save()(仅关本核中断)——两颗 CPU 同时进来就会把表写坏,
   而 futex syscall 在任何 CPU 上都能并发进入。改用真正的自旋锁。
*/
static spinlock_t g_futex_lock = SPINLOCK_INIT;

int futex_do_wake(uintptr_t uaddr, int count)
{
    task_t *wake[FUTEX_TABLE_SIZE];
    int woken = 0;
    uint64_t flags;

    spin_lock_irqsave(&g_futex_lock, &flags);
    for (int i = 0; i < FUTEX_TABLE_SIZE && woken < count; i++) {
        if (g_futex_table[i].uaddr == uaddr && g_futex_table[i].waiter != NULL) {
            wake[woken++] = g_futex_table[i].waiter;
            g_futex_table[i].waiter->sleep_expire_ns = 0;
            g_futex_table[i].uaddr = 0;
            g_futex_table[i].waiter = NULL;
        }
    }
    spin_unlock_irqrestore(&g_futex_lock, flags);

    /*
       唤醒放在锁外, 走与 pipe/completion 同一条 sched_unblock()：
       等待者可能还在这颗核上(已置 BLOCKED, 尚未切出), 不能直接
       state=READY + sched_enqueue, 否则会被另一颗核重复执行。
    */
    for (int i = 0; i < woken; i++)
        sched_unblock(wake[i]);
    return woken;
}

int sys_futex_wait(uint32_t *uaddr, uint32_t val, const void *timeout_user)
{
    uint32_t cur_val;
    uint64_t flags;
    uint64_t deadline = 0;

    /*
       用户指针一律经 copy_from_user_bytes 读：这是来自 syscall 参数的地址,
       裸解引用(原来的 *(volatile uint32_t *)uaddr)遇到坏地址就是内核态
       数据中止 → 整机挂死。见 CLAUDE.md 的用户指针规则。
    */
    if (copy_from_user_bytes(uaddr, &cur_val, sizeof(cur_val)) < 0)
        return -EFAULT;

    if (timeout_user) {
        struct {
            int64_t tv_sec;
            int64_t tv_nsec;
        } ts;
        if (copy_from_user_bytes(timeout_user, &ts, sizeof(ts)) < 0)
            return -EFAULT;
        if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000LL)
            return -EINVAL;
        deadline = timer_get_ns() + (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
    }

    spin_lock_irqsave(&g_futex_lock, &flags);

    /* 原子检查：若 *uaddr != val, 立即返回 EAGAIN */
    if (cur_val != val) {
        spin_unlock_irqrestore(&g_futex_lock, flags);
        return -EAGAIN;
    }

    /* 找空闲槽 */
    int slot = -1;
    for (int i = 0; i < FUTEX_TABLE_SIZE; i++) {
        if (g_futex_table[i].waiter == NULL) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        spin_unlock_irqrestore(&g_futex_lock, flags);
        return -ENOMEM;
    }

    task_t *cur = task_current();
    g_futex_table[slot].uaddr = (uintptr_t)uaddr;
    g_futex_table[slot].waiter = cur;
    cur->sleep_expire_ns = deadline;
    cur->state = TASK_BLOCKED;

    spin_unlock_irqrestore(&g_futex_lock, flags);

    /* 让出 CPU；被 futex_do_wake 设回 TASK_READY 后继续 */
    sched_schedule();

    /*
       timeout 到点由 tick 把任务唤醒，但 futex 表项不会自己消失；
       这里统一摘表：表里还有说明是超时，没有说明是被 futex_do_wake 唤醒。
    */
    bool timed_out = false;
    spin_lock_irqsave(&g_futex_lock, &flags);
    for (int i = 0; i < FUTEX_TABLE_SIZE; i++) {
        if (g_futex_table[i].uaddr == (uintptr_t)uaddr && g_futex_table[i].waiter == cur) {
            g_futex_table[i].uaddr = 0;
            g_futex_table[i].waiter = NULL;
            timed_out = true;
            break;
        }
    }
    spin_unlock_irqrestore(&g_futex_lock, flags);
    cur->sleep_expire_ns = 0;

    return timed_out ? -ETIMEDOUT : 0;
}

/* ────────────────────────────────────────────────────────────
   futex syscall 派发：仅支持 FUTEX_WAIT / FUTEX_WAKE 基本语义

   FUTEX_LOCK_PI / FUTEX_UNLOCK_PI / FUTEX_TRYLOCK_PI 显式返回
   ENOTSUP（而不是 ENOSYS）：musl 的 pthread_mutexattr_setprotocol()
   会拿 FUTEX_LOCK_PI 探测内核是否支持 PI，并把探测结果原样返回。
   uWSGI 只把 ENOTSUP 当成"非致命，继续用普通/robust mutex"，
   ENOSYS 会走 default 分支 exit(1)。我们不做 PI，就明确告诉它。
   ────────────────────────────────────────────────────────────
*/
#define FUTEX_LOCK_PI    6
#define FUTEX_UNLOCK_PI  7
#define FUTEX_TRYLOCK_PI 8
void futex_handler(uint64_t regs[6])
{
    uint32_t *uaddr = (uint32_t *)regs[0];
    int op = (int)regs[1] & ~(FUTEX_PRIVATE_FLAG | FUTEX_CLOCK_REALTIME);
    uint32_t val = (uint32_t)regs[2];
    /* FUTEX_WAKE: regs[2] 是唤醒数量 */
    if (op == FUTEX_WAIT)
        regs[0] = (uint64_t)(int64_t)sys_futex_wait(uaddr, val, (const void *)regs[3]);
    else if (op == FUTEX_WAKE)
        regs[0] = (uint64_t)(int64_t)futex_do_wake((uintptr_t)uaddr, (int)val);
    else if (op == FUTEX_LOCK_PI || op == FUTEX_UNLOCK_PI || op == FUTEX_TRYLOCK_PI)
        regs[0] = (uint64_t)(int64_t)-ENOTSUP;
    else
        regs[0] = (uint64_t)(int64_t)-ENOSYS;
}
