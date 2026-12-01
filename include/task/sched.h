/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

#ifndef KERNEL_TASK_SCHED_H
#define KERNEL_TASK_SCHED_H

/*
   include/task/sched.h — 调度器接口

   实现：NORMAL 轮转 + RT 优先级调度
    - run_queue：NORMAL 任务的 FIFO 双向链表
    - rt_queue[100] + rt_bitmap：SCHED_FIFO/RR 任务
    - idle 任务作为空队列时的回退任务
    - sched_tick() 由定时器 ISR 调用, 触发 NORMAL/RR 抢占
*/

#include "task/task.h"

struct cpu;

/*
   sched_rq_init - 初始化一个 CPU 的 NORMAL + RT 就绪队列
*/
void sched_rq_init(struct cpu *c);

/*
   sched_rt_throttle_set - 配置每核 RT 带宽限制

   @period_ns : 统计周期（纳秒）；0 = 关闭
   @runtime_ns: 每周期 RT 最多运行的纳秒数；0 或 >= period 表示不限制

   默认 1s / 950ms。调用者应在 RT 负载起来之前、任务上下文调用；
   会重置所有核的记账与限流状态（测试/调试用）。
*/
void sched_rt_throttle_set(uint64_t period_ns, uint64_t runtime_ns);

/* 本核当前是否处于 RT 限流状态（诊断/测试用）。 */
bool sched_rt_throttled(void);

/*
   sched_init - 初始化调度器
   @idle_task: boot 上下文对应的 idle 任务指针

   由 task_init() 调用, 不应被用户直接调用。
*/
void sched_init(task_t *idle_task);

/*
   sched_enqueue - 将任务加入就绪队列尾部
   @task: 状态必须为 TASK_READY
*/
void sched_enqueue(task_t *task);

/*
   sched_pick_class_cpu - 按执行类选一个初始 CPU（只在 fork/clone 创建时用）

   K3：exec_class=1（A100）返回 8..15 里的 round-robin；其它情况返回
   CPU_AFFINITY_ANY（不干预）。不做任何迁移。
*/
uint32_t sched_pick_class_cpu(uint32_t exec_class);

/*
   sched_dequeue - 将任务从就绪队列中移除
   @task: 要移除的任务(若不在队列中则无操作)
*/
void sched_dequeue(task_t *task);

/*
   sched_kill_task - 从远端把一个任务标成 DEAD 并移出调度队列

   exit_group 终止兄弟线程时用。在目标核的 rq_lock 下完成「摘链 + 置
   DEAD」，与目标任务自己的 sched_schedule()/sched_unblock() 串行化；
   正在运行的任务会收到 resched IPI，在下一个 trap 返回/调度点停下。
   只停止调度，不回收 pgd/内核栈（那仍走 task_exit 的 switch_done 路径）。
*/
void sched_kill_task(task_t *task);

/*
   sched_unblock - 把 BLOCKED 任务唤醒并(按需)入队

   与旧的 task_unblock 内联实现相比, 本函数：
     - 在目标核 rq_lock 下检查 state/on_cpu, 消除「任务还在跑就入队」；
     - 若任务仍在 on_cpu, 只置 wake_pending, 由它自己的调度器在切出时入队；
     - 真正入队到远端核时立刻发 resched IPI, 不等下一次 tick。

   可在任务/中断上下文调用。
*/
void sched_unblock(task_t *task);

/*
   sched_resched_cpu - 请求某颗核重新调度
   @cpu_id: 逻辑 CPU 编号

   置目标核的 need_resched, 并向远端核发 resched IPI。目标核可能正在：
     - 跑宿主任务/内核线程 → 中断返回路径上调度；
     - 跑 guest → IPI 被硬件路由为一次 VM-exit/HS trap, VMM 主循环顶部
       调 sched_check_and_yield() 让出 CPU。
   因此它同时是「跨核抢占 vCPU 任务」的入口。
*/
void sched_resched_cpu(uint32_t cpu_id);

/*
   sched_schedule - 执行一次调度

   将当前任务(若仍 RUNNING)重新入队尾部,
   从队头取下一个任务并切换过去。
   调用前中断状态不限；函数内部会临时关中断。
*/
void sched_schedule(void);

/*
   sched_tick - 定时器 tick 回调, 触发抢占式调度

   由 timer 驱动通过 timer_set_tick_cb() 注册后,
   在每个 timer 中断中被调用。
*/
void sched_tick(void);

/*
   sched_check_and_yield - 检查并执行重调度

   由异常返回路径、AP idle 循环和 vCPU 主循环调用。如果本核的
   need_resched(cpu_current()->need_resched)被置位, 则清除标志并
   执行 sched_schedule()。

   返回：true 表示发生了任务切换, false 表示没有。
*/
bool sched_check_and_yield(void);

/*
   sched_check_and_yield_from_trap - trap 返回前的调度检查
   @frame_ptr: 架构 trap_frame_t 指针

   AArch64/RISC-V：返回用户态时按 need_resched 调度；返回内核态时
   仅在 preemptible() 为 true 时调度。
*/
bool sched_check_and_yield_from_trap(void *frame_ptr);

/*
   sched_set_pi_boost - 设置任务的 rt_mutex 继承优先级（0 = 清除）

   调用者不得持有 rq_lock。READY 任务会被就地重新入队；RUNNING/BLOCKED
   任务只更新字段，下一次入队时生效。
*/
void sched_set_pi_boost(task_t *t, uint8_t prio);

/* ── 架构钩子(实现在 kernel/task/<arch>/sched.c)───────────── */

/*
   arch_sched_prev_pgd_slot / arch_sched_next_pgd - 传给 arch_task_switch 的页表参数

   RISC-V 的"首次进入用户进程延迟切 satp"和"内核任务恢复内核根表"两个
   特例收在 arch 实现里；AArch64/x86_64 直接传 mm->pgd。
*/
uint64_t **arch_sched_prev_pgd_slot(task_t *prev);
uint64_t *arch_sched_next_pgd(task_t *next);

#endif /* KERNEL_TASK_SCHED_H */
