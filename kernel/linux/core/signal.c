/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   signal.c - 内核信号子系统(投递 + 三个 syscall 处理器)

   从 kernel/linux/syscall.c 抽出。包含：
     - deliver_pending_signals(): syscall 返回用户态前选取并投递一个信号
     - sigaction_handler():       rt_sigaction (Linux 13)
     - sigprocmask_handler():     rt_sigprocmask (Linux 14)
     - sigreturn_handler():       rt_sigreturn (Linux 15)

   入口字符(Ctrl+C / 普通 stdin)的 UART → ringbuf 投递路径仍位于
   syscall.c 中(signal_check_uart()), 因其耦合 g_termios 全局状态。
*/
#include "linux/syscall.h"
#include "linux/syscall_internal.h"
#include "klog.h"
#include "task/task.h"
#include "linux/signal.h"
#include "string.h"
#include "arch.h"
#include "exception.h"
#include "mm/user_layout.h"

/* ── deliver_pending_signals ────────────────────────────────────
   在 syscall 即将返回用户态前调用(且 syscall_abi_set_ret 已执行)。
   选取最低编号的待投递信号, 执行 SIG_DFL / SIG_IGN / 用户 handler。
   用户 handler 通过在用户栈上构建 sigframe 实现。
   ───────────────────────────────────────────────────────────────
*/
void deliver_pending_signals(task_t *t, trap_frame_t *frame)
{
    uint64_t unblocked = t->pending_sigs & ~t->blocked_sigs;
    if (!unblocked)
        return;

    /* 取最低编号的待投递信号 */
    int sig = 0;
    for (int i = 0; i < NSIG; i++) {
        if (unblocked & (1ULL << i)) {
            sig = i + 1;
            break;
        }
    }
    if (!sig)
        return;

    /* 清除待投递位 */
    t->pending_sigs &= ~(1ULL << (sig - 1));

    /* NULL signal_struct 等价于全 SIG_DFL；helper 会填好默认值。 */
    sig_action_t act;
    task_sigaction_get(t, sig, &act);
    uint64_t sa_handler = act.sa_handler;
    uint64_t sa_restorer = act.sa_restorer;
    uint64_t sa_mask = act.sa_mask;

    if (sa_handler == SIG_IGN)
        return; /* 忽略 */

    if (sa_handler == SIG_DFL) {
        /* 默认动作：SIGCHLD/SIGCONT/SIGURG/SIGWINCH/SIGTTIN/SIGTTOU/SIGTSTP → 忽略；其余 → 终止 */
        switch (sig) {
        case SIGCHLD:
        case SIGCONT:
        case SIGURG:
        case SIGWINCH:
        case SIGTTIN:
        case SIGTTOU:
        case SIGTSTP:
            return;
        default:
            /* 默认动作终止进程是**正常退出路径**：LTP 每个测例都会 kill 一批
               子进程(SIGKILL)，用户程序崩溃也是走这里(SIGSEGV)。按 INFO 打会
               在串口上刷出成百上千行, 按项目规则降为 DEBUG(task 模块)。 */
            KLOG_MODULE_DEBUG(LOG_MODULE_TASK, "[signal] pid=%u: SIG_DFL sig=%d → exit(%d)\n", t->id, sig, 128 + sig);
            t->exit_signal = sig;
            sys_exit(128 + sig);
            return; /* unreachable */
        }
    }

    /* 在 handler 执行期间屏蔽本信号(+ sa_mask) */
    t->sig_saved_blocked = t->blocked_sigs;
    t->blocked_sigs |= (1ULL << (sig - 1)) | (sa_mask & ~((1ULL << (SIGKILL - 1)) | (1ULL << (SIGSTOP - 1))));

    /*
       在用户栈上压入当前 trap_frame(已含 syscall 返回值), 建立 sigframe。

       用户栈地址一律经 copy_to_user_bytes 写(可能跨页, 可能未映射)：
       裸 memcpy 一旦踩到未映射页就是内核态数据中止 → 整机挂死。
       写失败就 goto sigframe_fault 回滚：不设 sig_frame_sp, 不改 trap_frame,
       信号重新置回 pending 并恢复 blocked 掩码, 等下次再投递。
    */
#if ARCH_X86_64
    {
        sa_restorer = USER_SIGRET_PAGE;
        uint64_t usp = frame->rsp & ~15ULL; /* 16 字节对齐 */
        usp -= sizeof(trap_frame_t);
        if (copy_to_user_bytes(frame, (void *)usp, sizeof(trap_frame_t)) < 0)
            goto sigframe_fault;
        uint64_t frame_addr = usp;       /* sigframe 起始地址 */
        uint64_t ret_addr = sa_restorer; /* 返回地址 = restorer */
        usp -= 8;
        if (copy_to_user_bytes(&ret_addr, (void *)usp, sizeof(ret_addr)) < 0)
            goto sigframe_fault;
        t->sig_frame_sp = frame_addr;
        frame->rsp = usp;
        frame->rip = sa_handler;
        frame->rdi = (uint64_t)(uint32_t)sig; /* 第一个参数 */
        frame->rflags &= ~(1ULL << 10);       /* 清 DF */
    }
#elif ARCH_AARCH64
    {
        uint64_t usp = frame->usp & ~15ULL;
        /* 如果 sa_restorer == 0, 在栈上放一个 rt_sigreturn 蹦床 */
        if (sa_restorer == 0) {
            uint32_t tramp[2];
            tramp[0] = 0xd2801168u; /* mov x8, #139 */
            tramp[1] = 0xd4000001u; /* svc #0 */
            /*
               留 16 字节(8 字节蹦床 + 8 字节填充)。原来只减 8：后面再减
               sizeof(trap_frame_t)(272, 16 的倍数)，handler 的 SP 就变成
               8 mod 16。AArch64 PCS 要求 SP 16 字节对齐；handler 里
               tst_res_ 之类的 stp/str q 会触发 SP alignment fault
               (ESR EC=0x26)，LTP rt_sigaction01 真机就是这么挂的。
            */
            usp -= 16;
            if (copy_to_user_bytes(tramp, (void *)usp, sizeof(tramp)) < 0)
                goto sigframe_fault;
            sa_restorer = usp;
        }
        usp -= sizeof(trap_frame_t);
        if (copy_to_user_bytes(frame, (void *)usp, sizeof(trap_frame_t)) < 0)
            goto sigframe_fault;
        t->sig_frame_sp = usp;
        frame->usp = usp;
        frame->r[0] = (uint64_t)(uint32_t)sig; /* x0 = signum */
        frame->r[30] = sa_restorer;            /* lr  = restorer */
        frame->elr = sa_handler;
    }
#elif ARCH_RISCV64
    {
        uint64_t usp = frame->x[2] & ~15ULL;
        /* 如果 sa_restorer == 0, 在栈上放一个 rt_sigreturn 蹦床 */
        if (sa_restorer == 0) {
            uint32_t tramp[2];
            tramp[0] = 0x08b00893u; /* li a7, 139 */
            tramp[1] = 0x00000073u; /* ecall */
            usp -= 8;
            if (copy_to_user_bytes(tramp, (void *)usp, sizeof(tramp)) < 0)
                goto sigframe_fault;
            sa_restorer = usp;
        }
        usp -= sizeof(trap_frame_t);
        if (copy_to_user_bytes(frame, (void *)usp, sizeof(trap_frame_t)) < 0)
            goto sigframe_fault;
        t->sig_frame_sp = usp;
        frame->x[2] = usp;                      /* sp */
        frame->x[10] = (uint64_t)(uint32_t)sig; /* a0 = signum */
        frame->x[1] = sa_restorer;              /* ra = restorer */
        frame->sepc = sa_handler;
    }
#endif

    KLOG_SYSCALL("[signal] pid=%u: deliver sig=%d handler=0x%llx restorer=0x%llx\n", t->id, sig, sa_handler,
                 sa_restorer);
    return;

sigframe_fault:
    /*
       用户栈不可写(地址被改坏 / 未映射 / 跨页)：回滚上面已做的状态改动,
       让信号回到"待投递", 并且不设 sig_frame_sp —— 否则 rt_sigreturn
       会去读一段根本没写成功的垃圾。内核侧 trap_frame 保持原样, 任务继续跑。
       相比原来的裸 memcpy(踩到未映射页 = 内核态数据中止 = 整机挂死),
       这里退化成"信号暂时投递不出去"。
    */
    t->pending_sigs |= (1ULL << (sig - 1));
    t->blocked_sigs = t->sig_saved_blocked;
    KLOG_WARN("[signal] pid=%u: sig=%d failed to write sigframe to user stack, delivery left pending\n", t->id, sig);
}

/* ── rt_sigaction ─────────────────────────────────────────────── */
void sigaction_handler(uint64_t regs[6], task_t *current)
{
    int sig = (int)regs[0];
    const struct kernel_sigaction *act = (const struct kernel_sigaction *)regs[1];
    struct kernel_sigaction *old = (struct kernel_sigaction *)regs[2];
    size_t sigsetsize = (size_t)regs[3];

    if (sigsetsize != sizeof(uint64_t)) {
        regs[0] = (uint64_t)(int64_t)-EINVAL;
        return;
    }

    if (sig < 1 || sig > NSIG || sig == SIGKILL || sig == SIGSTOP) {
        regs[0] = (uint64_t)(int64_t)-EINVAL;
        return;
    }
    if (old) {
        sig_action_t prev;
        task_sigaction_get(current, sig, &prev);
        old->sa_handler = prev.sa_handler;
        old->sa_flags = prev.sa_flags;
        old->sa_restorer = prev.sa_restorer;
        old->sa_mask = prev.sa_mask;
    }
    if (act) {
        sig_action_t next;
        next.sa_handler = act->sa_handler;
        next.sa_flags = act->sa_flags;
        next.sa_restorer = act->sa_restorer;
        next.sa_mask = act->sa_mask;
        if (task_sigaction_set(current, sig, &next) < 0) {
            regs[0] = (uint64_t)(int64_t)-ENOMEM;
            return;
        }
    }
    regs[0] = 0;
}

/* ── rt_sigprocmask ───────────────────────────────────────────── */
void sigprocmask_handler(uint64_t regs[6], task_t *current)
{
    int how = (int)regs[0];
    const uint64_t *nset = (const uint64_t *)regs[1];
    uint64_t *oset = (uint64_t *)regs[2];

    if (oset && copy_to_user_bytes(&current->blocked_sigs, oset, sizeof(current->blocked_sigs)) < 0) {
        regs[0] = (uint64_t)(int64_t)-EFAULT;
        return;
    }
    if (nset) {
        uint64_t set;
        if (copy_from_user_bytes(nset, &set, sizeof(set)) < 0) {
            regs[0] = (uint64_t)(int64_t)-EFAULT;
            return;
        }
        /* SIGKILL / SIGSTOP 不可屏蔽 */
        uint64_t m = set & ~((1ULL << (SIGKILL - 1)) | (1ULL << (SIGSTOP - 1)));
        if (how == SIG_BLOCK)
            current->blocked_sigs |= m;
        else if (how == SIG_UNBLOCK)
            current->blocked_sigs &= ~m;
        else if (how == SIG_SETMASK)
            current->blocked_sigs = m;
        else {
            regs[0] = (uint64_t)(int64_t)-EINVAL;
            return;
        }
    }
    regs[0] = 0;
}

void sigpending_handler(uint64_t regs[6], task_t *current)
{
    uint64_t *uset = (uint64_t *)regs[0];
    size_t sigsetsize = (size_t)regs[1];
    uint64_t pending = current->pending_sigs & current->blocked_sigs;

    if (sigsetsize != sizeof(uint64_t)) {
        regs[0] = (uint64_t)(int64_t)-EINVAL;
        return;
    }
    if (!uset) {
        regs[0] = (uint64_t)(int64_t)-EFAULT;
        return;
    }
    regs[0] = (copy_to_user_bytes(&pending, uset, sizeof(pending)) >= 0) ? 0 : (uint64_t)(int64_t)-EFAULT;
}

/*
   signal_deliver_from_trap - 在 trap 返回用户态之前投递一个待处理信号

   由各架构的异常/中断返回路径调用(AArch64 的 HANDLE_IRQ,
   x86_64 与 RISC-V 的公共 stub)。

   为什么必须有这一步：deliver_pending_signals() 的另一处调用点在 syscall
   返回路径上, 而纯用户态自旋, 不发任何 syscall 的任务永远不会经过那里。
   LTP 的 setsid01 正是这种形态 ——

       void do_child_2(void) { for (;;) ; }        // 子进程死循环
       父进程: setsid(); kill(pid, SIGKILL); wait(&status);   // 期望 status==9

   没有 trap 返回路径上的投递, SIGKILL 永远不生效, 子进程不死, 父进程
   wait() 永远等下去, 整个测试卡死。只有从用户态陷入时才投递：
   内核态陷入时 frame 不是用户现场, 改它没有意义。
*/
void signal_deliver_from_trap(void *frame_ptr)
{
    task_t *current = task_current();
    if (!current || !current->is_user_process || !frame_ptr)
        return;

#if ARCH_AARCH64
    trap_frame_t *frame = (trap_frame_t *)frame_ptr;
    if ((frame->spsr & 0xfUL) != 0)
        return; /* 来自 EL1, 非用户现场 */
    deliver_pending_signals(current, frame);
#elif ARCH_X86_64
    trap_frame_t *frame = (trap_frame_t *)frame_ptr;
    if ((frame->cs & 3u) != 3u)
        return; /* CS.RPL != 3, 来自内核 */
    deliver_pending_signals(current, frame);
#elif ARCH_RISCV64
    trap_frame_t *frame = (trap_frame_t *)frame_ptr;
    if (frame->sstatus & SSTATUS_SPP)
        return; /* 来自 S 态, 非用户现场 */
    deliver_pending_signals(current, frame);
#else
    (void)frame_ptr;
#endif
}

/* ── rt_sigreturn ─────────────────────────────────────────────── */
void sigreturn_handler(uint64_t regs[6], task_t *current, trap_frame_t *frame)
{
    /* 从信号 handler 返回：恢复进入 handler 前的 trap_frame */
    if (current->sig_frame_sp) {
        trap_frame_t *saved = (trap_frame_t *)current->sig_frame_sp;
        /*
           sigframe 在用户栈上, 且这是用户可控的地址(handler 里能改 sp,
           也能 munmap 那段栈), 必须经 copy_from_user_bytes 读：裸 memcpy
           踩到坏地址就是内核态数据中止 → 整机挂死。
           该接口先校验再拷贝, 失败时 frame 不会被写坏半截。
        */
        if (copy_from_user_bytes(saved, frame, sizeof(trap_frame_t)) < 0) {
            /*
               读不回来：不清 sig_frame_sp(用户修正栈指针后还能重试),
               不动 blocked_sigs, 不改 trap_frame, 直接返回 -EFAULT。
            */
            regs[0] = (uint64_t)(int64_t)-EFAULT;
            return;
        }
        current->sig_frame_sp = 0;
        /* 恢复信号投递前的 blocked_sigs */
        current->blocked_sigs = current->sig_saved_blocked;
        /* 让 syscall_abi_set_ret 写入已恢复帧中的正确寄存器值(幂等) */
#if ARCH_X86_64
        regs[0] = frame->rax;
#elif ARCH_AARCH64
        regs[0] = frame->r[0];
#elif ARCH_RISCV64
        regs[0] = frame->x[10];
#endif
    } else {
        regs[0] = 0;
    }
}

/* ── kill (Linux 129) ──────────────────────────────────────────
   pid > 0 : 单进程; pid == 0 / -1 : 当前 pgid; pid < -1 : (-pid) pgid
   sig == 0 : 仅做存在性检查
   ──────────────────────────────────────────────────────────────
*/
void kill_handler(uint64_t regs[6], task_t *current)
{
    int pid = (int)(int32_t)regs[0];
    int sig = (int)regs[1];

    if (sig < 0 || sig > NSIG) {
        regs[0] = (uint64_t)(int64_t)-EINVAL;
        return;
    }

    if (sig == 0) {
        regs[0] = 0;
        return;
    }

    if (pid > 0) {
        task_t *tgt = task_find_by_id((uint32_t)pid);
        if (!tgt) {
            regs[0] = (uint64_t)(int64_t)-ESRCH;
            return;
        }
        task_send_signal(tgt, sig);
    } else if (pid == 0) {
        if (!task_send_signal_to_pgid(current->pgid, sig)) {
            regs[0] = (uint64_t)(int64_t)-ESRCH;
            return;
        }
    } else if (pid == -1) {
        /* 简化：向 current 的 pgid 广播 */
        if (!task_send_signal_to_pgid(current->pgid, sig)) {
            regs[0] = (uint64_t)(int64_t)-ESRCH;
            return;
        }
    } else {
        /* pid < -1: send to process group (-pid) */
        uint32_t pgid = (uint32_t)(-(int64_t)pid);
        if (pgid == 0 || !task_send_signal_to_pgid(pgid, sig)) {
            regs[0] = (uint64_t)(int64_t)-ESRCH;
            return;
        }
    }
    regs[0] = 0;
}

/* ── tkill (Linux 130) ─────────────────────────────────────────
   旧接口：按 tid 向单个任务发送信号。
   ──────────────────────────────────────────────────────────────
*/
void tkill_handler(uint64_t regs[6])
{
    int tid = (int)(int32_t)regs[0];
    int sig = (int)regs[1];

    if (sig == 0) {
        regs[0] = 0;
        return;
    }

    task_t *tgt = task_find_by_id((uint32_t)tid);
    if (!tgt) {
        regs[0] = (uint64_t)(int64_t)-ESRCH;
        return;
    }
    task_send_signal(tgt, sig);
    regs[0] = 0;
}

/* ── tgkill (Linux 131) ────────────────────────────────────────
   tgid 是线程组 leader 的 PID(不是 pgid)。
   ──────────────────────────────────────────────────────────────
*/
void tgkill_handler(uint64_t regs[6])
{
    int tgid = (int)(int32_t)regs[0];
    int tid = (int)(int32_t)regs[1];
    int sig = (int)regs[2];

    if (sig == 0) {
        regs[0] = 0;
        return;
    }

    task_t *tgt = task_find_by_id((uint32_t)tid);
    uint32_t tgt_tgid = tgt ? (tgt->tgid ? tgt->tgid : tgt->id) : 0;
    if (!tgt || (tgid > 0 && (uint32_t)tgid != tgt_tgid)) {
        regs[0] = (uint64_t)(int64_t)-ESRCH;
        return;
    }
    task_send_signal(tgt, sig);
    regs[0] = 0;
}

/* ── 信号投递与进程组广播（Linux 进程语义）──────────────────────
   这些函数原来在 kernel/task/task.c。task 只保留 TCB / 调度原语，
   Linux 的 pending/blocked/进程组语义放在这里。
   ─────────────────────────────────────────────────────────────── */
extern task_t g_task_pool[TASK_MAX];
extern bool g_slot_occupied[TASK_MAX];

/* ── task_send_signal ────────────────────────────────────── */
void task_send_signal(task_t *t, int sig)
{
    if (!t || sig < 1 || sig > NSIG)
        return;
    t->pending_sigs |= (1ULL << (sig - 1));

    /*
       睡眠点（nanosleep / socket 阻塞 / 管道）都在 task_block()/sched_schedule
       里，只有信号能让它们提前醒。默认动作通常是终止，不唤醒就永远看不到
       这个信号 —— 典型现象是 Ctrl+C 停不掉阻塞在 recvfrom 的 ping。
       只醒"会被真正投递"的信号（SIG_IGN/SIGCHLD 等不算），与
       task_signal_pending_effective() 的判据保持一致。
    */
    if (t->state == TASK_BLOCKED && (t->sleep_expire_ns != 0 || task_signal_pending_effective(t)))
        task_unblock(t);
}

/*
   task_signal_pending_effective - 有没有"真正会打断阻塞"的信号

   判据必须和 deliver_pending_signals() 的动作表一致：
   SIG_IGN、以及 SIG_DFL 本身就是忽略的几个信号(SIGCHLD 等)不算。
   管道阻塞和 nanosleep 都用它，避免两处各写一份、慢慢漂移。
*/
bool task_signal_pending_effective(task_t *t)
{
    if (!t)
        return false;

    uint64_t unblocked = t->pending_sigs & ~t->blocked_sigs;
    while (unblocked) {
        uint64_t low = unblocked & (~unblocked + 1); /* 最低置位 */
        int sig = 0;
        while (low > 1) {
            low >>= 1;
            sig++;
        }
        int signo = sig + 1;
        unblocked &= unblocked - 1;

        sig_action_t act;
        task_sigaction_get(t, signo, &act);
        uint64_t h = act.sa_handler;
        if (h == SIG_IGN)
            continue;
        if (h != SIG_DFL)
            return true;

        switch (signo) {
        case SIGCHLD:
        case SIGCONT:
        case SIGURG:
        case SIGWINCH:
        case SIGTTIN:
        case SIGTTOU:
        case SIGTSTP:
            continue;
        default:
            return true;
        }
    }
    return false;
}

/* ── task_send_signal_to_pgid ────────────────────────────── */
int task_send_signal_to_pgid(uint32_t pgid, int sig)
{
    if (!pgid)
        return 0;
    int count = 0;
    for (uint32_t i = 0; i < TASK_MAX; i++) {
        if (g_slot_occupied[i] && g_task_pool[i].pgid == pgid && g_task_pool[i].state != TASK_DEAD &&
            g_task_pool[i].state != TASK_ALLOCATING && g_task_pool[i].is_user_process) {
            task_send_signal(&g_task_pool[i], sig);
            count++;
        }
    }
    return count;
}

/* ── sigaltstack ──────────────────────────────────────────────────
   aarch64/riscv64 的 132，x86_64 的 131。之前 x86_64 是“返回 0 的
   stub”，aarch64 直接落到 Unknown/ENOSYS —— Python 的 faulthandler
   在 aarch64 上初始化就报 `OSError: [Errno 38] Function not implemented`，
   拿不到 C 层崩溃的 Python 栈。

   这里做最小实现：记录每任务的备用栈，并在 get 时返回旧值。信号投递
   还没有真正切到 ss_sp（SA_ONSTACK 的栈切换未接），但对“坏内存访问后
   在普通栈上打 traceback”已经够用。
*/
#define SS_ONSTACK 1
#define SS_DISABLE 2

struct user_stack_t {
    uint64_t ss_sp;
    int32_t ss_flags;
    uint32_t __pad;
    uint64_t ss_size;
};

static struct {
    uint64_t sp;
    uint64_t size;
} g_altstack[TASK_MAX];

void sigaltstack_handler(uint64_t regs[6], task_t *current)
{
    uint32_t slot = current->id % TASK_MAX;
    struct user_stack_t old;

    old.ss_sp = g_altstack[slot].sp;
    old.ss_size = g_altstack[slot].size;
    old.ss_flags = (old.ss_size != 0) ? 0 : SS_DISABLE;

    if (regs[1] != 0 && copy_to_user_bytes(&old, (void *)regs[1], sizeof(old)) < 0) {
        regs[0] = (uint64_t)(int64_t)-EFAULT;
        return;
    }

    if (regs[0] != 0) {
        struct user_stack_t ss;
        if (copy_from_user_bytes((void *)regs[0], &ss, sizeof(ss)) < 0) {
            regs[0] = (uint64_t)(int64_t)-EFAULT;
            return;
        }
        if (ss.ss_flags & SS_ONSTACK) {
            regs[0] = (uint64_t)(int64_t)-EINVAL;
            return;
        }
        if (ss.ss_flags & SS_DISABLE) {
            g_altstack[slot].sp = 0;
            g_altstack[slot].size = 0;
        } else {
            if (ss.ss_sp == 0 || ss.ss_size == 0) {
                regs[0] = (uint64_t)(int64_t)-EINVAL;
                return;
            }
            g_altstack[slot].sp = ss.ss_sp;
            g_altstack[slot].size = ss.ss_size;
        }
    }
    regs[0] = 0;
}
