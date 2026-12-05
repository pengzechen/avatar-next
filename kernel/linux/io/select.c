/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   io/select.c - select / pselect6 处理器

   使用 fd_poll() 统一接口查询 fd 就绪状态。
*/
#include "linux/syscall_internal.h"
#include "linux/fs/fd/fd_pool.h"
#include "linux/io/epoll.h"
#include "task/task.h"
#include "task/sched.h"

void select_handler(uint64_t regs[6], uint64_t syscall_num, task_t *current)
{
    int nfds = (int)regs[0];
    unsigned long *rfds = (unsigned long *)regs[1];
    unsigned long *wfds = (unsigned long *)regs[2];
    unsigned long *efds = (unsigned long *)regs[3];
    int64_t timeout_ms;
    if (syscall_num == X86_SYS_SELECT) {
        struct {
            int64_t tv_sec;
            int64_t tv_usec;
        } *tv = (void *)regs[4];
        if (!tv)
            timeout_ms = -1;
        else if (tv->tv_sec == 0 && tv->tv_usec == 0)
            timeout_ms = 0;
        else
            timeout_ms = tv->tv_sec * 1000 + tv->tv_usec / 1000;
    } else {
        struct kernel_timespec *ts = (struct kernel_timespec *)regs[4];
        if (!ts)
            timeout_ms = -1;
        else if (ts->tv_sec == 0 && ts->tv_nsec == 0)
            timeout_ms = 0;
        else
            timeout_ms = ts->tv_sec * 1000 + ts->tv_nsec / 1000000;
    }
    if (nfds < 0)
        nfds = 0;
    if (nfds > 1024)
        nfds = 1024;
    int nwords = (nfds + 63) / 64;

    /*
       pselect6 的 sigmask：GNU make 的 jobserver 在 pselect 期间用空
       sigmask 原子地放开 SIGCHLD，靠 SIGCHLD 打断等待去回收子进程并
       归还 token。我们原先完全忽略这个参数，而 make 在进入 pselect 前
       是阻塞 SIGCHLD 的 —— 于是子进程退出后 select 永远看不到信号，
       make 在 job server 上自旋，第 3 个 job 永远不启动（实测 -j2 随
       便一个 4 目标任务都只跑前两个）。

       这里按“pselect 期间放开全部信号”处理（make 传的正是空 sigset），
       返回前恢复。更完整的 per-sigset 语义以后再做。
    */
    uint64_t saved_blocked = 0;
    bool pselect = (syscall_num == LINUX_SYS_PSELECT6 && current != NULL);
    if (pselect) {
        saved_blocked = current->blocked_sigs;
        current->blocked_sigs = 0;
    }

    unsigned long r_in[16] = { 0 }, w_in[16] = { 0 }, e_in[16] = { 0 };
    if (rfds)
        for (int i = 0; i < nwords; i++)
            r_in[i] = rfds[i];
    if (wfds)
        for (int i = 0; i < nwords; i++)
            w_in[i] = wfds[i];
    if (efds)
        for (int i = 0; i < nwords; i++)
            e_in[i] = efds[i];

    uint64_t deadline_ns = 0;
    if (timeout_ms > 0)
        deadline_ns = kernel_get_ns() + (uint64_t)timeout_ms * 1000000ULL;

    int ready = 0;
    for (;;) {
        signal_check_uart();
        if (current && (current->pending_sigs & ~current->blocked_sigs)) {
            if (pselect)
                current->blocked_sigs = saved_blocked;
            regs[0] = (uint64_t)(int64_t)-EINTR;
            return;
        }
        ready = 0;
        if (rfds)
            for (int i = 0; i < nwords; i++)
                rfds[i] = 0;
        if (wfds)
            for (int i = 0; i < nwords; i++)
                wfds[i] = 0;
        if (efds)
            for (int i = 0; i < nwords; i++)
                efds[i] = 0;
        for (int fd = 0; fd < nfds; fd++) {
            int w = fd >> 6, b = fd & 63;
            unsigned long mask = 1UL << b;
            uint32_t poll_ev = 0;
            bool need = (r_in[w] & mask) || (w_in[w] & mask) || (e_in[w] & mask);
            if (need)
                poll_ev = fd_poll(current, fd);

            if ((r_in[w] & mask) && (poll_ev & EPOLLIN)) {
                if (rfds)
                    rfds[w] |= mask;
                ready++;
            }
            if ((w_in[w] & mask) && (poll_ev & EPOLLOUT)) {
                if (wfds)
                    wfds[w] |= mask;
                ready++;
            }
            if ((e_in[w] & mask) && (poll_ev & (EPOLLERR | EPOLLHUP))) {
                if (efds)
                    efds[w] |= mask;
                ready++;
            }
        }
        if (ready > 0 || timeout_ms == 0) {
            if (pselect)
                current->blocked_sigs = saved_blocked;
            regs[0] = (uint64_t)ready;
            return;
        }
        if (timeout_ms > 0 && kernel_get_ns() >= deadline_ns) {
            if (pselect)
                current->blocked_sigs = saved_blocked;
            regs[0] = 0;
            return;
        }
        task_yield();
    }
}
