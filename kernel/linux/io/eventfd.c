/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   io/eventfd.c — eventfd2(2) 的内核对象

   语义（与 Linux 对齐的常用部分）：
     - read 必须 >= 8 字节；返回 8，把 8 字节小端 u64 写回用户。
       计数为 0 时阻塞（O_NONBLOCK 返回 EAGAIN）；
       计数为 UINT64_MAX 时读返回 EAGAIN（这个值被保留，避免
       "全取"看起来像溢出）。
     - write 必须 >= 8 字节；只取前 8 字节。值 UINT64_MAX 是 EINVAL；
       加完会溢出时阻塞（O_NONBLOCK 返回 EAGAIN）。
     - EFD_SEMAPHORE：read 每次取 1，而不是取走全部。
     - poll：count > 0 → EPOLLIN；count < UINT64_MAX → EPOLLOUT。

   并发：每个对象一把自旋锁保护 count 和等待者槽位。等待者把
   state 置 TASK_BLOCKED、发布槽位，然后放锁 sched_schedule() —— 与
   ksock_wait() 相同的顺序，避免"另一个 CPU 在 check 和 sleep 之间
   写入 + 唤醒"的丢失唤醒。唤醒方在锁内摘槽位，放锁后再
   task_unblock()。
*/
#include "linux/io/eventfd.h"
#include "linux/fs/fd/fd_pool.h"
#include "linux/io/epoll.h"
#include "linux/signal.h"
#include "linux/syscall_internal.h"
#include "task/task.h"
#include "task/sched.h"
#include "fs/vfs.h"
#include "spinlock.h"
#include "klog.h"
#include "string.h"

#define EVENTFD_MAX_VAL (~(uint64_t)0)

typedef struct {
    bool in_use;
    bool semaphore;
    uint64_t count;
    struct task *blocked_reader;
    struct task *blocked_writer;
    spinlock_t lock;
} eventfd_t;

static eventfd_t g_eventfds[EVENTFD_MAX];

static eventfd_t *eventfd_get(int idx)
{
    if (idx < 0 || idx >= EVENTFD_MAX)
        return NULL;
    if (!g_eventfds[idx].in_use)
        return NULL;
    return &g_eventfds[idx];
}

/*
   把一个 eventfd 对象的变化通知给所有引用它的 fd（dup/fork 会有多个
   fd_obj 共享同一个 vfs_file_t）。epoll_ctl 注册的是 fd 池槽位，所以
   这里必须遍历池子逐个匹配。
*/
static void eventfd_notify(int idx, uint32_t events)
{
    int cap = fd_pool_capacity();
    for (int i = 0; i < cap; i++) {
        vfs_file_t *f = fd_obj_file(&g_fd_pool[i]);
        if (vfs_file_matches_eventfd(f, idx))
            fd_notify_waiters(i, events);
    }
}

int eventfd_alloc(uint64_t initval, bool semaphore)
{
    for (int i = 0; i < EVENTFD_MAX; i++) {
        if (g_eventfds[i].in_use)
            continue;

        eventfd_t *e = &g_eventfds[i];
        memset(e, 0, sizeof(*e));
        e->in_use = true;
        e->semaphore = semaphore;
        e->count = initval;
        spinlock_init(&e->lock);
        return i;
    }
    return -24; /* EMFILE */
}

void eventfd_release(int idx)
{
    eventfd_t *e = eventfd_get(idx);
    if (!e)
        return;

    uint64_t flags;
    spin_lock_irqsave(&e->lock, &flags);
    struct task *r = e->blocked_reader;
    struct task *w = e->blocked_writer;
    e->blocked_reader = NULL;
    e->blocked_writer = NULL;
    e->in_use = false;
    e->count = 0;
    spin_unlock_irqrestore(&e->lock, flags);

    if (r)
        task_unblock(r);
    if (w)
        task_unblock(w);
}

/*
   等待 count 变化。调用者不持锁，且**已经在外面查过一次条件**；
   这里在锁内复查一次再发布槽位，否则会出现这样的丢失唤醒：

       读者查 count==0 →（写者写入并唤醒，但没有槽位可摘）→ 读者
       发布槽位并睡下 → 再也没人唤醒它

   返回 true 表示"被信号打断"。val 只在 for_write 时使用。
*/
static bool eventfd_wait(eventfd_t *e, struct task **slot, bool for_write, uint64_t val)
{
    uint64_t flags;
    spin_lock_irqsave(&e->lock, &flags);

    if (for_write ? (EVENTFD_MAX_VAL - e->count >= val) : (e->count > 0)) {
        spin_unlock_irqrestore(&e->lock, flags);
        return false; /* 条件已经满足，回去取数据/写数据 */
    }

    task_t *cur = task_current();
    if (!cur) {
        spin_unlock_irqrestore(&e->lock, flags);
        return false;
    }

    /*
       状态和槽位必须在同一把锁里发布：写入方拿到锁时要么看到槽位已发布
       （于是能唤醒），要么还没看到 —— 那么它释放锁之后我们重查 count
       一定看得到它刚写入的值。
    */
    cur->state = TASK_BLOCKED;
    *slot = cur;
    spin_unlock_irqrestore(&e->lock, flags);

    /*
       信号可能刚好落在"检查 pending"和"发布槽位"之间。task_send_signal()
       只唤醒 state==BLOCKED 的任务，所以这里补一次 self-unblock：
       任务还在 CPU 上时 sched_unblock() 只会置 wake_pending，
       sched_schedule() 会立刻返回，不会真的睡死。
    */
    if (task_signal_pending_effective(cur))
        task_unblock(cur);

    sched_schedule();

    spin_lock_irqsave(&e->lock, &flags);
    if (*slot == cur)
        *slot = NULL;
    spin_unlock_irqrestore(&e->lock, flags);

    return task_signal_pending_effective(cur);
}

int eventfd_read(int idx, void *buf, size_t len, bool nonblock)
{
    eventfd_t *e = eventfd_get(idx);
    if (!e)
        return -9; /* EBADF */
    if (!buf)
        return -14; /* EFAULT */
    if (len < sizeof(uint64_t))
        return -22; /* EINVAL */

    for (;;) {
        uint64_t flags;
        spin_lock_irqsave(&e->lock, &flags);

        if (e->count > 0) {
            uint64_t val;
            if (e->semaphore) {
                val = 1;
                e->count -= 1;
            } else {
                /* Linux 对 count==UINT64_MAX 的 read 返回 EAGAIN，而不是
                   把这个保留值当数据交出去。 */
                if (e->count == EVENTFD_MAX_VAL) {
                    spin_unlock_irqrestore(&e->lock, flags);
                    return -11; /* EAGAIN */
                }
                val = e->count;
                e->count = 0;
            }

            struct task *w = e->blocked_writer;
            e->blocked_writer = NULL;
            spin_unlock_irqrestore(&e->lock, flags);

            memcpy(buf, &val, sizeof(val));
            if (w)
                task_unblock(w);
            /* 计数变小了，之前因溢出而睡的写者现在可以写。 */
            eventfd_notify(idx, EPOLLOUT);
            return (int)sizeof(uint64_t);
        }

        if (nonblock) {
            spin_unlock_irqrestore(&e->lock, flags);
            return -11; /* EAGAIN */
        }

        /* 已有读者在等：eventfd 不支持多读者同时阻塞，按 EAGAIN 处理，
           避免两个任务抢同一个槽位互相顶掉。 */
        if (e->blocked_reader) {
            spin_unlock_irqrestore(&e->lock, flags);
            return -11;
        }
        spin_unlock_irqrestore(&e->lock, flags);

        if (eventfd_wait(e, &e->blocked_reader, false, 0))
            return -4; /* EINTR */
    }
}

int eventfd_write(int idx, const void *buf, size_t len, bool nonblock)
{
    eventfd_t *e = eventfd_get(idx);
    if (!e)
        return -9; /* EBADF */
    if (!buf)
        return -14; /* EFAULT */
    if (len < sizeof(uint64_t))
        return -22; /* EINVAL */

    uint64_t val;
    memcpy(&val, buf, sizeof(val));
    if (val == EVENTFD_MAX_VAL)
        return -22; /* EINVAL：这个值被保留 */

    for (;;) {
        uint64_t flags;
        spin_lock_irqsave(&e->lock, &flags);

        if (EVENTFD_MAX_VAL - e->count >= val) {
            e->count += val;

            struct task *r = e->blocked_reader;
            e->blocked_reader = NULL;
            spin_unlock_irqrestore(&e->lock, flags);

            if (r)
                task_unblock(r);
            eventfd_notify(idx, EPOLLIN);
            return (int)sizeof(uint64_t);
        }

        if (nonblock) {
            spin_unlock_irqrestore(&e->lock, flags);
            return -11; /* EAGAIN */
        }

        if (e->blocked_writer) {
            spin_unlock_irqrestore(&e->lock, flags);
            return -11;
        }
        spin_unlock_irqrestore(&e->lock, flags);

        if (eventfd_wait(e, &e->blocked_writer, true, val))
            return -4; /* EINTR */
    }
}

uint32_t eventfd_poll(int idx)
{
    eventfd_t *e = eventfd_get(idx);
    if (!e)
        return 0;

    uint32_t revents = 0;
    uint64_t flags;
    spin_lock_irqsave(&e->lock, &flags);
    if (e->count > 0)
        revents |= EPOLLIN;
    if (e->count < EVENTFD_MAX_VAL)
        revents |= EPOLLOUT;
    spin_unlock_irqrestore(&e->lock, flags);
    return revents;
}

/* ── syscall 入口 ────────────────────────────────────────────────── */

void eventfd2_handler(uint64_t regs[6], task_t *current)
{
    uint32_t initval = (uint32_t)regs[0];
    int flags = (int)regs[1];

    if (flags & ~(EFD_SEMAPHORE | EFD_NONBLOCK | EFD_CLOEXEC)) {
        regs[0] = (uint64_t)(int64_t)-22; /* EINVAL */
        return;
    }

    int idx = eventfd_alloc(initval, (flags & EFD_SEMAPHORE) != 0);
    if (idx < 0) {
        regs[0] = (uint64_t)(int64_t)idx;
        return;
    }

    int pool = fd_pool_alloc();
    if (pool < 0) {
        eventfd_release(idx);
        regs[0] = (uint64_t)(int64_t)-23; /* ENFILE */
        return;
    }

    vfs_file_t *vf = NULL;
    if (vfs_create_eventfd_file(idx, (flags & EFD_NONBLOCK) ? 04000 : 0, &vf) != 0) {
        eventfd_release(idx);
        fd_pool_free(pool);
        regs[0] = (uint64_t)(int64_t)-23;
        return;
    }
    fd_obj_attach_vfs(pool, vf);

    int fd = task_alloc_fd(current, pool);
    if (fd < 0) {
        vfs_close(vf);
        fd_pool_free(pool);
        regs[0] = (uint64_t)(int64_t)-24; /* EMFILE */
        return;
    }

    if (flags & EFD_CLOEXEC)
        current->files->fd_cloexec[fd / 8] |= (uint8_t)(1U << (fd % 8));

    KLOG_SYSCALL("[eventfd] create: pid=%u fd=%d idx=%d init=%u flags=0x%x\n", current->id, fd, idx, initval, flags);
    regs[0] = (uint64_t)fd;
}
