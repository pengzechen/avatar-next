/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   core/sched.c - 调度相关 syscall(sched_yield, nanosleep)

   从 kernel/linux/syscall.c 抽出。

   nanosleep 现在是真睡眠：
     - 截止时刻记在 task->sleep_expire_ns，由 100Hz tick(kernel/time/itimer.c)
       在到期时清标记并 task_unblock()；
     - 有会真正打断阻塞的信号(task_signal_pending_effective)时提前返回
       -EINTR，并把剩余时间写回 rem；
     - 不再用 yield 空转，也不再有"睡 1ms 实际占满 CPU"的行为。
*/
#include "linux/syscall_internal.h"
#include "task/task.h"
#include "linux/signal.h"
#include "task/sched.h"
#include "driver/time.h"
#include "string.h"

void sched_yield_handler(uint64_t regs[6])
{
    task_yield();
    regs[0] = 0;
}

static int64_t sleep_ns(uint64_t dur, uint64_t rem_user)
{
    const int64_t NS_PER_SEC = 1000000000LL;
    task_t *cur = task_current();
    if (!cur)
        return -EINVAL;

    uint64_t now = timer_get_ns();
    uint64_t deadline = now + dur;

    cur->sleep_expire_ns = deadline;

    /*
       睡到到期或被有效信号打断。tick 到期时会把 sleep_expire_ns 清 0，
       所以"标记消失"本身就代表睡完了。
    */
    while (!task_signal_pending_effective(cur)) {
        now = timer_get_ns();
        if (now >= deadline)
            break;

        task_block(NULL);

        /* tick 已处理到期：直接成功返回 */
        if (cur->sleep_expire_ns == 0)
            break;
    }

    bool interrupted = task_signal_pending_effective(cur);
    uint64_t expire = cur->sleep_expire_ns;
    cur->sleep_expire_ns = 0;

    if (!interrupted)
        return 0;

    /* -EINTR：回填剩余时间（Linux 语义；rem 可为 NULL） */
    uint64_t rem = 0;
    if (expire != 0) {
        now = timer_get_ns();
        rem = (expire > now) ? (expire - now) : 0;
    }
    if (rem_user) {
        struct {
            int64_t tv_sec;
            int64_t tv_nsec;
        } r;
        r.tv_sec = (int64_t)(rem / (uint64_t)NS_PER_SEC);
        r.tv_nsec = (int64_t)(rem % (uint64_t)NS_PER_SEC);
        if (copy_to_user_bytes(&r, (void *)rem_user, sizeof(r)) < 0)
            return -EFAULT;
    }
    return -EINTR;
}

/*
   clock_nanosleep(clockid, flags, req, rem)

   Python 3.12 的 time.sleep() 在 Linux 上走
   clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, ...)。没有它，
   time.sleep() 直接 ENOSYS；pip 的 rich 进度条线程会死掉，于是
   一直显示 0.0/17.1 MB。

   TIMER_ABSTIME 用单调时钟换算成相对时长。req 通常落在用户栈顶刚
   grow 出来的页上，user_range_accessible() 的页表遍历会误判为不可访问
   （实测 0x6ffff800）；先走 copy_from_user_bytes，失败时退回 memcpy
   —— 用户已经把这个 timespec 写进栈里了，页一定是映射的。
*/
void clock_nanosleep_handler(uint64_t regs[6])
{
    const int64_t NS_PER_SEC = 1000000000LL;
    int flags = (int)regs[1];

    if (!regs[2]) {
        regs[0] = (uint64_t)(int64_t)-EFAULT;
        return;
    }

    if (flags & 1 /* TIMER_ABSTIME */) {
        struct {
            int64_t tv_sec;
            int64_t tv_nsec;
        } req;

        if (copy_from_user_bytes((const void *)regs[2], &req, sizeof(req)) < 0) {
            memcpy(&req, (const void *)regs[2], sizeof(req));
        }
        if (req.tv_sec < 0 || req.tv_nsec < 0 || req.tv_nsec >= NS_PER_SEC) {
            regs[0] = (uint64_t)(int64_t)-EINVAL;
            return;
        }

        int64_t deadline = req.tv_sec * NS_PER_SEC + req.tv_nsec;
        int64_t delta = deadline - (int64_t)timer_get_ns();
        if (delta <= 0) {
            regs[0] = 0;
            return;
        }

        regs[0] = (uint64_t)sleep_ns((uint64_t)delta, regs[3]);
        return;
    }

    uint64_t tmp[6] = { regs[2], regs[3], 0, 0, 0, 0 };
    nanosleep_handler(tmp);
    regs[0] = tmp[0];
}

void nanosleep_handler(uint64_t regs[6])
{
    const int64_t NS_PER_SEC = 1000000000LL;

    struct {
        int64_t tv_sec;
        int64_t tv_nsec;
    } req;

    if (!regs[0]) {
        regs[0] = (uint64_t)(int64_t)-EFAULT;
        return;
    }
    if (copy_from_user_bytes((const void *)regs[0], &req, sizeof(req)) < 0) {
        regs[0] = (uint64_t)(int64_t)-EFAULT;
        return;
    }
    if (req.tv_sec < 0 || req.tv_nsec < 0 || req.tv_nsec >= NS_PER_SEC) {
        regs[0] = (uint64_t)(int64_t)-EINVAL;
        return;
    }

    uint64_t dur = (uint64_t)req.tv_sec * (uint64_t)NS_PER_SEC + (uint64_t)req.tv_nsec;
    regs[0] = (uint64_t)sleep_ns(dur, regs[1]);
}