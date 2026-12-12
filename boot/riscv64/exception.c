/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   boot/riscv64/exception.c — RISC-V 64-bit S-mode 异常/中断 C 分发器

   提供：
     exception_init()   — 设置 stvec, 配置异常入口
     irq_install()      — 注册 scause 对应的中断处理函数
     handle_exception() — 从 exception.S 调用, 分发陷阱
*/

#include "exception.h"
#include "klog.h"
#include "linux/syscall_trace.h"
#include "debug/backtrace.h"
#include "arch/riscv64/sysreg.h"
#include "arch/riscv64/hext.h" /* READ_HSTATUS：必须走数值 CSR, 见该文件顶部的警告 */
#include "linux/syscall.h"
#include "linux/syscall_internal.h"
#include "platform/platform_ops.h"
#include "task/cpu.h"
#include "task/task.h"
#include "linux/signal.h"

/* 中断处理函数表, 索引 = scause 低位(去掉 bit63 后的中断编号) */
#define MAX_IRQ_CAUSES 16
static irq_handler_t interrupt_handlers[MAX_IRQ_CAUSES];

/*
   riscv_vec_vlenb_probe_insn 是 kernel/task/riscv64/vec_regs.S 里那条
   `csrr a0, 0xc22`（读 vlenb）的地址。没有 V 扩展的核上它必然触发
   非法指令，同步异常路径据此做一次性的“探测恢复”，见 handle_exception。
*/
extern char riscv_vec_vlenb_probe_insn[];

/* ── 公共接口：注册中断处理函数 ────────────────────────────────── */

void irq_install(int cause, irq_handler_t h)
{
    if (cause >= 0 && cause < MAX_IRQ_CAUSES)
        interrupt_handlers[cause] = h;
}

/*
   riscv_dispatch_host_irq — 给 VMM 的 guest 陷阱向量复用宿主中断分派

   见 include/arch/riscv64/exception.h 的说明。等价于 handle_exception 里
   `interrupt_handlers[irq](frame_ptr)` 那一行, 只是不经过 trap_frame
   的保存/恢复(现场已在 hext_trap_vector 里保存)。
*/
void riscv_dispatch_host_irq(uint64_t cause, void *frame)
{
    if (cause < MAX_IRQ_CAUSES && interrupt_handlers[cause])
        interrupt_handlers[cause](frame);
}

/* ── exception_init ─────────────────────────────────────────────── */

/* Debug counters */
volatile uint64_t g_exception_entry_count = 0;
volatile uint64_t g_exception_code = 0;
volatile uint64_t g_exception_sepc = 0;
volatile uint64_t g_rv_irq_from_kernel = 0;
volatile uint64_t g_rv_irq_from_user = 0;
static volatile uint64_t g_rv_non_timer_irq_count = 0;

/* fatal=true 用于内核态异常(随后停机), false 用于用户态异常(只投递信号)。
   用户态异常不是内核错误, 寄存器现场按 DEBUG 打 —— LOG=info 的串口上不该
   因为用户程序踩空指针就刷一片红色。 */
#define RV_REG_LOG(...) \
    do { \
        if (fatal) \
            KLOG_ERROR(__VA_ARGS__); \
        else \
            KLOG_DEBUG(__VA_ARGS__); \
    } while (0)

static void rv_dump_trap_regs(trap_frame_t *frame, bool fatal)
{
    static const char *const reg_names[] = {
        "zero", "ra", "sp", "gp", "tp", "t0", "t1", "t2", "s0", "s1", "a0",  "a1",  "a2", "a3", "a4", "a5",
        "a6",   "a7", "s2", "s3", "s4", "s5", "s6", "s7", "s8", "s9", "s10", "s11", "t3", "t4", "t5", "t6",
    };

    for (int i = 1; i < 32; i += 4) {
        int end = i + 4 > 32 ? 32 : i + 4;
        if (end - i == 4) {
            RV_REG_LOG("  %s=0x%lx %s=0x%lx %s=0x%lx %s=0x%lx\n", reg_names[i], frame->x[i], reg_names[i + 1],
                       frame->x[i + 1], reg_names[i + 2], frame->x[i + 2], reg_names[i + 3], frame->x[i + 3]);
        } else {
            for (int j = i; j < end; j++)
                RV_REG_LOG("  %s=0x%lx\n", reg_names[j], frame->x[j]);
        }
    }
}

void riscv_kernel_interrupt_enable(void)
{
    CSR_SET(sstatus, SSTATUS_SIE);
}

void riscv_kernel_interrupt_disable(void)
{
    CSR_CLEAR(sstatus, SSTATUS_SIE);
}

void exception_init(void)
{
    /* trap_vector 在 exception.S 中定义(.align 4, 直接模式) */
    extern void trap_vector(void);

    /* 写入 stvec, bits[1:0] = 00 表示 Direct 模式 */
    WRITE_STVEC((uint64_t)trap_vector);

    /*
       注意：不在此处使能 sstatus.SIE(内核态中断开关)。
       trap_vector 已能保存 S->S 的完整现场；这里仍保持 SIE=0,
       由调度器和 timer 初始化完成后的显式开关决定何时允许内核态收中断。
    */

    /*
       使能 sstatus.SUM(Supervisor User Memory access)。
       置 1 后 S 模式可直接读写带 PTE_U 的用户页面,
       使 syscall 处理函数能直接解引用用户空间指针(如 write buf)。
    */
    CSR_SET(sstatus, 1UL << 18); /* bit 18 = SUM */

    KLOG_INFO("RISC-V exception init: stvec=0x%lx, SUM enabled (SIE initially 0)\n", (uint64_t)trap_vector);
}

/* ── handle_exception ───────────────────────────────────────────── *
   由 exception.S 的 trap_vector 调用, 参数为 trap_frame_t *
*/
void handle_exception(void *frame_ptr)
{
    trap_frame_t *frame = (trap_frame_t *)frame_ptr;
    uint64_t cause = frame->scause;
    uint64_t code = cause & ~SCAUSE_INTERRUPT_BIT;

    /* 更新调试计数器 */
    g_exception_entry_count++;
    g_exception_code = code;
    g_exception_sepc = frame->sepc;

    /* 调试：打印异常基本信息 */
    if (!(cause & SCAUSE_INTERRUPT_BIT)) {
        /*
           KLOG_ERROR("[exception] sync: code=%llu pc=0x%lx stval=0x%lx sstatus=0x%lx\n",
                      code, frame->sepc, frame->stval, frame->sstatus);
        */
    }

    if (cause & SCAUSE_INTERRUPT_BIT) {
        /* ── 中断路径 ──────────────────────────────────────────── */
        uint64_t irq = cause & ~SCAUSE_INTERRUPT_BIT;
        cpu_t *cpu = cpu_current();

        cpu->irq_depth++;

        if (irq != CAUSE_SUPERVISOR_TIMER) {
            /* ISR 上下文 + 逐中断一行, 必须采样 */
            // KLOG_WARN_SAMPLE(
            //     "[riscv irq] non-timer IRQ #%llu cause=%llu mode=%c sepc=0x%lx sstatus=0x%lx stval=0x%lx\n",
            //     (unsigned long long)++g_rv_non_timer_irq_count, irq, (frame->sstatus & SSTATUS_SPP) ? 'S' : 'U',
            //     frame->sepc, frame->sstatus, frame->stval);
        }

        if (frame->sstatus & SSTATUS_SPP) {
            /* 内核态收到中断的计数。曾在这里打一行确认, 太吵 —— 需要时把下面
               计数配合 KLOG_DEBUG 打开即可。
            */
            g_rv_irq_from_kernel++;
        } else {
            g_rv_irq_from_user++;
        }

        if (irq < MAX_IRQ_CAUSES && interrupt_handlers[irq]) {
            interrupt_handlers[irq](frame_ptr);
        }
        cpu->irq_depth--;
    } else {
        /* ── 同步异常路径 ────────────────────────────────────── */
        if (code == CAUSE_USER_ECALL) {
            /* RISC-V ecall: sepc 指向 ecall 本身, 需手动前进到下一条 */
            frame->sepc += 4;

            /*
               现场已完整保存在 frame 里，可以打开 SIE：长 syscall
               （文件系统/等待输入等）不再把整颗核的 IRQ 延迟拖到毫秒级。
               timer 中断只置 need_resched；用户进程的内核侧不会在任意
               C 代码点被抢占（trap_preempt_kernel_side 对
               is_user_process 返回 false）。返回 trap_vector 前恢复
               SIE=0，signal/调度检查和 sret 路径保持原有约定。
            */
            CSR_SET(sstatus, SSTATUS_SIE);
            syscall_handler(frame);
            CSR_CLEAR(sstatus, SSTATUS_SIE);
            return;
        }

        /*
           探测式非法指令恢复：没有 V 扩展的核上，riscv_vec_probe() 在
           kernel/task/riscv64/vec_regs.S 里读 vlenb(0xc22) 必然非法。
           只放行**精确命中那条指令**的情况：sepc 前进 4 字节返回，汇编
           已经把 a0 预置成 0，于是探测函数拿到 0（= 本核没有 V）。
           其它任何非法指令都不受影响，仍走下面的错误/停机路径。
        */
        if (code == CAUSE_ILLEGAL_INSN && frame->sepc == (uint64_t)(uintptr_t)riscv_vec_vlenb_probe_insn) {
            frame->sepc += 4;
            return;
        }

        /* 用户态 page fault → 投递 SIGSEGV 而不是 shutdown */
        if ((code == CAUSE_INSN_PAGE_FAULT || code == CAUSE_LOAD_PAGE_FAULT || code == CAUSE_STORE_PAGE_FAULT) &&
            !(frame->sstatus & SSTATUS_SPP)) {
            task_t *t = task_current();
            if (t && t->is_user_process) {
                /* 用户态异常不是内核错误(内核只负责投递信号), 现场按 DEBUG 打。 */
                KLOG_DEBUG("[exception] user page fault sig=SIGSEGV pid=%u pc=0x%lx va=0x%lx\n", t->id, frame->sepc,
                           frame->stval);
                rv_dump_trap_regs(frame, false);
                /* 崩溃现场：环形缓冲常开, 这里直接把该 pid 最近的 syscall 打出来 */
                syscall_trace_dump((uint16_t)t->id, SYSCALL_TRACE_DUMP_MAX);
                task_send_signal(t, SIGSEGV);
                deliver_pending_signals(t, frame);
                return;
            }
        }

        /* 走到这里说明不是"可投递信号的用户态异常"——内核态异常/非法状态,
           这才是 ERROR。 */
        KLOG_ERROR("[exception] sync: code=%llu pc=0x%lx stval=0x%lx sstatus=0x%lx satp=0x%lx\n", code, frame->sepc,
                   frame->stval, frame->sstatus, CSR_READ(satp));

        /* 其他异常：打印简单信息后挂起 */
        if (code == CAUSE_INSN_PAGE_FAULT || code == CAUSE_LOAD_PAGE_FAULT || code == CAUSE_STORE_PAGE_FAULT ||
            code == CAUSE_INSN_GUEST_PAGE_FAULT || code == CAUSE_LOAD_GUEST_PAGE_FAULT ||
            code == CAUSE_STORE_GUEST_PAGE_FAULT) {
            const char *fault_type = (code == CAUSE_INSN_PAGE_FAULT)         ? "Inst"
                                     : (code == CAUSE_LOAD_PAGE_FAULT)       ? "Load"
                                     : (code == CAUSE_STORE_PAGE_FAULT)      ? "Store"
                                     : (code == CAUSE_INSN_GUEST_PAGE_FAULT) ? "Inst-G"
                                     : (code == CAUSE_LOAD_GUEST_PAGE_FAULT) ? "Load-G"
                                                                             : "Store-G";
            uint64_t sstatus_val = frame->sstatus;
            uint64_t satp_val = CSR_READ(satp);
#if defined(PLATFORM_SG2002)
            KLOG_ERROR("%s PF: pc=0x%lx va=0x%lx sstatus=0x%lx(SPP=%u) satp=0x%lx(PPN=0x%lx)\n", fault_type,
                       frame->sepc, frame->stval, sstatus_val, (unsigned)((sstatus_val >> 8) & 1), satp_val,
                       satp_val & 0xfffffffffffULL);
#else
            /* 注意：这里必须是 0x600。写符号名 hstatus 会被汇编成
               0x200(vsstatus), 印出来的 SPV/SPVP 就是别的寄存器的位 ——
               详见 include/arch/riscv64/hext.h 顶部的警告。
               K3 的 A100（hart 8–15）没有 H 扩展，读 hstatus 会非法指令；
               这种 hart 上故障时 hstatus 打 0 即可。
            */
            uint64_t hstatus_val = 0;
            struct cpu *self = arch_cpu_self_get();

            if (self != NULL && self->cpu_id < AVATAR_MAX_CPUS && g_cpu_has_h[self->cpu_id])
                hstatus_val = READ_HSTATUS();
            KLOG_ERROR(
                "%s PF: pc=0x%lx va=0x%lx sstatus=0x%lx(SPP=%u) hstatus=0x%lx(SPV=%u SPVP=%u) satp=0x%lx(PPN=0x%lx)\n",
                fault_type, frame->sepc, frame->stval, sstatus_val, (unsigned)((sstatus_val >> 8) & 1), hstatus_val,
                (unsigned)((hstatus_val >> 7) & 1), (unsigned)((hstatus_val >> 8) & 1), satp_val,
                satp_val & 0xfffffffffffULL);
#endif
            rv_dump_trap_regs(frame, true);
        }

        /*
           打调用栈, 回答"是谁调过来的"。

           用异常帧而不是当前栈：现在已经在异常处理程序里, 当前栈是处理程序
           自己的, 看不到出错的那条路径。
             sepc    = 出错的那条指令
             x[8]    = s0/fp, 帧指针
             x[2]    = sp, 出错时的栈指针(进了陷阱之后原值保存在帧里)

           这里保持 platform_shutdown() 而不是换成 platform_panic()：本函数
           原先就是关机, 改成死循环会改变对外行为。先打栈, 再关机, 既保住
           现场又不动语义。
        */
        backtrace_dump_fault(frame->sepc, frame->x[8], frame->x[2], frame->x[1]);

        platform_shutdown();
    }
}
