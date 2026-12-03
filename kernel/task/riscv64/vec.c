/*
   SPDX-License-Identifier: MIT

   kernel/task/riscv64/vec.c — RISC-V 向量（RVV）用户态上下文

   背景：
     K3 的 X100(0–7) 与 A100(8–15) 都有 V 扩展（VLEN 256 / 1024）。
     ncnn 之类的运行时会开多个 worker，线程数常常 > 核数，同一颗核上
     会发生两次用户态向量计算之间的任务切换；内核如果不保存 v0–v31，
     两个线程的向量寄存器会互相踩。trap_frame 只保存 f0–f31，没有向量。

   设计：
     - 只在任务切换点（sched_schedule → arch_task_switch 之前）保存/恢复，
       不在每个 trap 上做（4 KiB/trap 太贵，且内核自己不碰向量）。
     - sstatus.VS 由 boot/初始化置成 Initial；用户第一次执行向量指令后
       硬件置 Dirty。切出时只有 Dirty 才需要落盘。
     - 新任务第一次被调度时把向量寄存器清零，避免读到上一个任务的残留。
     - 不支持跨 VLEN 迁移：保存时的 vlenb 与当前核不一致就丢弃状态并清零
       （执行类模型本来就不允许 X100/A100 之间迁移）。
     - 信号处理帧里没有向量状态（已知限制，见 docs/hetero/K3_EXEC_CLASS.md）。

   缓冲区由 task.c 的静态池按 TCB 槽位分配，见 task_t.vec_state。
*/

#include "task/task.h"
#include "task/cpu.h"
#include "arch.h"
#include "string.h"
#include "klog.h"

/*
   RV_VEC_CONTEXT=0：关闭内核里的向量保存/恢复（sched 切换点和 exec 都
   不再执行任何向量指令），但 riscv_vec_probe() 仍然打开 sstatus.VS，
   用户态 ncnn 的 RVV 照常可用。

   为什么需要这个开关：K3 上 S-mode 执行 vle8.v 会报非法指令（U-mode 正常），
   在定位之前先让系统能启动、把 YOLO 跑通。8 个 AI worker / 8 颗 A100 是
   1:1 的，单进程 demo 不依赖内核保存向量上下文；多 AI 任务抢同一颗核时
   才会踩。修好后再切回 1。
*/
#ifndef RV_VEC_CONTEXT
#define RV_VEC_CONTEXT 1
#endif

#if ARCH_RISCV64

#define RV_SSTATUS_VS_MASK    (3UL << 9)
#define RV_SSTATUS_VS_INITIAL (1UL << 9)
#define RV_SSTATUS_VS_DIRTY   (3UL << 9)

extern void riscv_vec_save_regs(void *buf);
extern void riscv_vec_load_regs(const void *buf);
/* vec_regs.S：无 V 时安全返回 0（靠异常处理恢复那一条 csrr，见该文件注释） */
extern uint64_t riscv_vec_vlenb_probe(void);

static inline uint64_t rv_rd_sstatus(void)
{
    uint64_t v;

    __asm__ volatile("csrr %0, 0x100" : "=r"(v));
    return v;
}

static inline void rv_wr_sstatus(uint64_t v)
{
    __asm__ volatile("csrw 0x100, %0" ::"r"(v));
}

/*
   riscv_vec_probe - 探测 V 扩展并打开用户向量状态
   返回 vlenb（字节）；0 = 本核没有 V（例如 SG2002 的 C906）。

   不能无条件读 0xc22：没有 V 的核上它是非法指令。

   先用 sstatus.VS 做快速判断：规范规定 V 未实现时 VS 是只读 0，
   SG2002/C906 这类真硬件走这条分支就够了。但**不能只靠它** ——
   QEMU 的 rv64imafdch（有 H、无 V）模型上 VS 可写、读回非 0，会误判。
   所以最终结论由 riscv_vec_vlenb_probe() 决定：它在 vec_regs.S 里，
   读 vlenb 的那条 csrr 被异常处理特殊放行，无 V 时返回 0。
*/
uint64_t riscv_vec_probe(void)
{
    uint64_t ss = 0, ss2 = 0, vlenb = 0;

    __asm__ volatile("csrr %0, 0x100" : "=r"(ss));
    ss = (ss & ~RV_SSTATUS_VS_MASK) | RV_SSTATUS_VS_INITIAL;
    rv_wr_sstatus(ss);
    ss2 = rv_rd_sstatus();

    if ((ss2 & RV_SSTATUS_VS_MASK) != 0) {
        vlenb = riscv_vec_vlenb_probe();
        if (vlenb != 0)
            return vlenb;
    }

    /*
       没有 V：把误写进去的 VS 清回 Off（真硬件上 VS 本来就读作 0，
       这一步是无害的 no-op）。否则 QEMU 这个模型上会留下一个假的
       "Initial" 状态，虽然不影响功能，但没有意义。
    */
    ss = rv_rd_sstatus();
    rv_wr_sstatus(ss & ~RV_SSTATUS_VS_MASK);
    return 0;
}

static void vec_copy_meta(uint64_t *dst, uint64_t vlenb)
{
    /* 布局与 vec.S 一致：寄存器区之后依次是 vlenb/vtype/vl/vstart/vcsr */
    dst[512] = vlenb; /* 4096 */
    dst[513] = 0;     /* 4104: vtype = e8,m1 */
    dst[514] = vlenb; /* 4112: vl = VLMAX(e8,m1) */
    dst[515] = 0;     /* 4120: vstart */
    dst[516] = 0;     /* 4128: vcsr */
}

/*
   riscv_vec_switch - 任务切换时保存 prev、恢复 next 的向量状态

   调用点：sched_schedule() 在 arch_task_switch() 之前、本核关中断。
   只处理 TASK_DOMAIN_USER；内核线程/idle 不碰向量。
*/
void riscv_vec_switch(task_t *prev, task_t *next)
{
#if !RV_VEC_CONTEXT
    (void)prev;
    (void)next;
    return;
#else
    uint64_t vlenb = cpu_current()->vlenb;
    uint64_t ss;

    if (vlenb == 0)
        return;

    ss = rv_rd_sstatus();
    if ((ss & RV_SSTATUS_VS_MASK) == 0) {
        /* 理论上 boot 已经置 Initial；这里兜底，避免向量指令非法 */
        rv_wr_sstatus((ss & ~RV_SSTATUS_VS_MASK) | RV_SSTATUS_VS_INITIAL);
        ss = rv_rd_sstatus();
    }

    if (prev && prev->domain == TASK_DOMAIN_USER && prev->vec_state &&
        (ss & RV_SSTATUS_VS_MASK) == RV_SSTATUS_VS_DIRTY) {
        riscv_vec_save_regs(prev->vec_state);
        prev->vec_len = (uint32_t)vlenb;
        prev->vec_valid = 1;
        /* 保存完把本核标成 clean，下一个任务从 Initial 开始 */
        rv_wr_sstatus((ss & ~RV_SSTATUS_VS_MASK) | RV_SSTATUS_VS_INITIAL);
    }

    if (!next || next->domain != TASK_DOMAIN_USER || !next->vec_state)
        return;

    if (next->vec_valid && next->vec_len == vlenb) {
        riscv_vec_load_regs(next->vec_state);
        rv_wr_sstatus((rv_rd_sstatus() & ~RV_SSTATUS_VS_MASK) | RV_SSTATUS_VS_DIRTY);
        return;
    }

    /*
       没有可恢复状态（新任务 / exec 后 / 跨 VLEN）：清零。
       不做“留着上一次的寄存器”这种 lazy 优化 —— 那会把上一个任务的
       向量数据泄漏给新任务。
    */
    memset(next->vec_state, 0, TASK_VEC_STATE_BYTES);
    vec_copy_meta((uint64_t *)next->vec_state, vlenb);
    riscv_vec_load_regs(next->vec_state);
    next->vec_valid = 0;
    next->vec_len = (uint32_t)vlenb;
    rv_wr_sstatus((rv_rd_sstatus() & ~RV_SSTATUS_VS_MASK) | RV_SSTATUS_VS_DIRTY);
#endif
}

/*
   riscv_vec_reset - execve 成功后丢掉旧程序的向量状态

   与切换点不同，exec 是在同一个任务上原地替换映像，不会经过
   sched_schedule()，所以必须显式清一次；否则新程序可能读到旧程序的
   v0–v31。失败路径不调用。
*/
void riscv_vec_reset(void)
{
    task_t *t = task_current();
#if !RV_VEC_CONTEXT
    if (t) {
        t->vec_valid = 0;
        t->vec_len = 0;
    }
    return;
#else
    uint64_t vlenb = cpu_current()->vlenb;
    uint64_t ss;

    if (vlenb == 0 || !t || !t->vec_state)
        return;

    ss = rv_rd_sstatus();
    if ((ss & RV_SSTATUS_VS_MASK) == 0)
        rv_wr_sstatus((ss & ~RV_SSTATUS_VS_MASK) | RV_SSTATUS_VS_INITIAL);

    memset(t->vec_state, 0, TASK_VEC_STATE_BYTES);
    vec_copy_meta((uint64_t *)t->vec_state, vlenb);
    riscv_vec_load_regs(t->vec_state);
    t->vec_valid = 0;
    t->vec_len = (uint32_t)vlenb;
    rv_wr_sstatus((rv_rd_sstatus() & ~RV_SSTATUS_VS_MASK) | RV_SSTATUS_VS_INITIAL);
#endif
}

#endif /* ARCH_RISCV64 */
