/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   kernel/task/task.c — 内核任务生命周期管理

   提供：
     task_init()    — 初始化任务子系统(boot 上下文 → idle 任务)
     task_create()  — 从静态池分配任务并加入调度队列
     task_yield()   — 主动让出 CPU
     task_exit()    — 终止当前任务
     task_current() — 返回当前运行任务
     task_trampoline() — 新任务的启动入口(汇编通过 ret 跳转到此)
*/

#include "spinlock.h"
#include "task/task.h"
#include "linux/process.h"
#include "assert.h"
#include "barrier.h"
#include "klog.h"
#include "fs/fs_lock.h"
#include "fs/process_fs.h"
#include "string.h"
#include "task/cpu.h"
#include "task/preempt.h"
#include "task/sched.h"
#include "task/switch.h"
#include "driver/time.h"
#include "linux/signal.h"
#include "mm/mm_vm.h"
#include "mm/user_layout.h"
#include "mm/vm_user.h"

/* ── 静态任务池 ──────────────────────────────────────────── */

task_t g_task_pool[TASK_MAX];

/*
   任务栈池：16 字节对齐, 确保 AArch64/x86_64 的 SP 对齐要求。
   每个栈独立分配, 互不重叠。
*/
uint8_t g_task_stacks[TASK_MAX][TASK_STACK_SIZE] __attribute__((aligned(16)));

#if ARCH_RISCV64
/*
   每任务 RVV 上下文池，按 TCB 槽位一一对应（task_alloc_slot 里挂到
   task->vec_state）。只在 riscv64 上编译：其它架构没有向量状态，
   不要为它们白占 256 KiB BSS。
*/
static uint8_t g_vec_states[TASK_MAX][TASK_VEC_STATE_BYTES] __attribute__((aligned(64)));
#endif

/*
   槽位是否已被认领。任务池是 BSS 清零的，空闲槽的 state 恰为 0 == TASK_READY，
   所以“空闲/已占用”不能从 state 推断，只能看这里。
*/
bool g_slot_occupied[TASK_MAX];

uint32_t g_task_id_cnt = 0;

/* ── 槽表的锁 ────────────────────────────────────────────── *
   保护 g_slot_occupied[], 各 TCB 里"这个槽归谁/还活着吗"那几个字段
   (state / parent_id / id), 以及 id 分配。
   锁内只做"改状态, 占位"这种 O(1) 的事；释放用户页表要走几百页,
   放到锁外做(先用 state = TASK_ALLOCATING 把槽占住, 别人就不会碰)。
*/
static spinlock_t g_task_pool_lock = SPINLOCK_INIT;

/* 任务 id 分配。原来是无保护的 `g_task_id_cnt++`, 两核同时 fork 会撞 id。 */
uint32_t task_alloc_id(void)
{
    return __atomic_fetch_add(&g_task_id_cnt, 1U, __ATOMIC_RELAXED);
}

/*
   slot_is_reapable_orphan_locked - 持锁调用：这个 DEAD 槽现在能收吗？

   光看 state == TASK_DEAD 是不够的 —— 僵尸要留给父进程 wait4 取退出码,
   谁都能收就把退出码丢了(实测：父进程 waitpid 自己的直接子进程拿到
   ECHILD, SMP=1 下都有 8%)。只有"没人会再来 wait 它"的才收：

     - parent_id == 0：压根没有父进程(idle / 内核线程)
     - 父进程已经不在了：槽被释放, 或父进程自己也 DEAD

   其余情况等它爹来收。这也顺带修掉 fork 路径那个"回收任意 DEAD 槽"的
   循环 —— 它让 A 进程的 fork 把 B 进程还没 wait 的僵尸收走。
*/
static bool slot_is_reapable_orphan_locked(uint32_t idx)
{
    task_t *t = &g_task_pool[idx];
    if (!g_slot_occupied[idx] || t->state != TASK_DEAD)
        return false;
    /*
       DEAD 只代表“不在调度队列里”，不代表已经离开自己的内核栈/页表/TCB。
       等 arch_task_switch 把 switch_done 置 1 之后才能收。没置位时先跳过，
       以后某次 task_alloc_slot() 再看 —— 不能在这里等，调用方持有池锁。
    */
    if (!__atomic_load_n(&t->switch_done, __ATOMIC_ACQUIRE))
        return false;
    if (t->parent_id == 0)
        return true;

    for (uint32_t i = 0; i < TASK_MAX; i++) {
        if (!g_slot_occupied[i] || g_task_pool[i].id != t->parent_id)
            continue;
        /* 找到父进程：它只要还活着(非 DEAD), 就轮不到我们收 */
        return g_task_pool[i].state == TASK_DEAD;
    }
    return true; /* 父进程的槽已经没了 */
}

/*
   slot_take_and_free - 收掉一个已经被占住的槽(state == TASK_ALLOCATING)

   调用者必须已经在锁内把它标成 TASK_ALLOCATING(占位),
   这里在锁外做重活, 最后回锁内释放槽位。
*/
static void slot_take_and_free(uint32_t idx)
{
    task_t *task = &g_task_pool[idx];
    uint64_t flags;

    KLOG_DEBUG("[task] Reaping dead task slot %u (id=%u, pgd=0x%llx)\n", idx, task->id,
               task->mm ? (uint64_t)task->mm->pgd : 0);

    /*
       锁外释放进程级对象：signal_struct 可能被线程组共享；mm 的最后一个
       引用会销毁用户页表（几百页，不能占着全池的锁）。
    */
    task_release_objects(task);

    spin_lock_irqsave(&g_task_pool_lock, &flags);
    g_slot_occupied[idx] = 0;
    task->stack_base = NULL;
    spin_unlock_irqrestore(&g_task_pool_lock, flags);
}

/* ── 内部：分配/释放任务槽 ──────────────────────────────── */

/*
   task_alloc_slot - 认领一个空闲任务槽(已清零, 栈已刷图案)

   fork 路径也走这里(以前它内联抄了一份自己的循环, 于是漏掉了
   cpu_affinity / preempt_count 的初始化 —— 那两个字段是复用的 TCB 里
   上一个占位者的残值, preempt_count 非 0 会让新任务永久不可抢占)。
   清零的代价(sizeof(task_t) + 16KB 栈)相比 fork 要拷的几百页可以忽略。
*/
task_t *task_alloc_slot(void)
{
    /* 先试着回收"没人会来 wait"的僵尸槽 */
    for (;;) {
        uint64_t flags;
        uint32_t victim = TASK_MAX;
        spin_lock_irqsave(&g_task_pool_lock, &flags);
        for (uint32_t i = 0; i < TASK_MAX; i++) {
            if (!slot_is_reapable_orphan_locked(i))
                continue;
            g_task_pool[i].state = TASK_ALLOCATING; /* 占住 */
            victim = i;
            break;
        }
        spin_unlock_irqrestore(&g_task_pool_lock, flags);
        if (victim == TASK_MAX)
            break;
        slot_take_and_free(victim);
    }

    uint64_t flags;
    spin_lock_irqsave(&g_task_pool_lock, &flags);
    for (uint32_t i = 0; i < TASK_MAX; i++) {
        if (g_slot_occupied[i])
            continue;
        task_t *task = &g_task_pool[i];
        g_slot_occupied[i] = 1;
        task->state = TASK_ALLOCATING;
        task->stack_base = g_task_stacks[i];
        spin_unlock_irqrestore(&g_task_pool_lock, flags);

        /* 槽已归本调用者, 锁外清零 */
        memset(task, 0, sizeof(*task));
        task->state = TASK_ALLOCATING;
        task->stack_base = g_task_stacks[i];
#if ARCH_RISCV64
        task->vec_state = g_vec_states[i];
#endif
        /* 0 是合法 CPU；用哨兵区分“从未运行过”，避免首次运行被算成迁移。 */
        task->last_run_cpu = (uint32_t)-1;

        /* Linux 进程属性默认值由 syscall 层填入（clone/exec 会覆盖）。 */
        task_linux_defaults_init(task);
        /*
           把整块栈刷成已知图案：配合 task_stack_used() 量"这个任务实际用掉
           多少栈"。arch_init_task_stack() 稍后会在栈顶写好初始帧, 其余部分
           保持图案 —— 高水位就是"从栈底往上第一处非图案的位置"。

           为什么值得留：内核任务栈是静态数组挨着放的(g_task_stacks[N][...]),
           溢出会直接踩坏邻居任务的栈/TCB, 症状是"隔壁任务莫名其妙崩",
           而不是栈溢出的任务自己崩 —— 实测宿主 busybox 就是这么被写坏的
           (见 vcpu_task_fn 里那段说明)。有数字才能定 size, 不然只能靠翻倍赌。
        */
        memset(task->stack_base, TASK_STACK_MAGIC, TASK_STACK_SIZE);
        /*
           每个任务至少需要一份 mm（内核线程/vCPU/idle 只是占位 pgd）。
           files/fs 属于 Linux 用户进程，由 task_user_objects_alloc() 按需分配，
           不再让 RT/vCPU 任务为 fd 表和 cwd 付代价。
        */
        if (!task_basic_objects_alloc(task)) {
            KLOG_ERROR("[task] task_alloc_slot: no free mm object\n");
            spin_lock_irqsave(&g_task_pool_lock, &flags);
            g_slot_occupied[i] = 0;
            task->stack_base = NULL;
            spin_unlock_irqrestore(&g_task_pool_lock, flags);
            return NULL;
        }
        /* 默认 affinity = ANY：让 sched_enqueue round-robin 分发到所有核。
           调用方(如 vcpu_task_create)可在 enqueue 前覆盖。
        */
        task->cpu_affinity = CPU_AFFINITY_ANY;
        task->exec_class = 0;
        return task;
    }
    spin_unlock_irqrestore(&g_task_pool_lock, flags);
    return NULL;
}

/*
   task_reap_dead - 回收一个已退出任务的资源

   调用者(wait4 / exec wrapper)已经读过它的退出码, 所以这里不做
   "父进程还在不在"的判断 —— 但会防重入：先把 state 从 DEAD 改成
   ALLOCATING 占住, 并发的第二个调用者就进不来了。
*/
void task_reap_dead(task_t *task)
{
    if (!task)
        return;
    uint32_t idx = (uint32_t)(task - g_task_pool);
    if (idx >= TASK_MAX)
        return;

    uint64_t flags;
    spin_lock_irqsave(&g_task_pool_lock, &flags);
    bool mine = (task->state == TASK_DEAD);
    uint32_t id = task->id;
    spin_unlock_irqrestore(&g_task_pool_lock, flags);
    if (!mine)
        return; /* 别人已经收过了 */

    /*
       DEAD 之后、arch_task_switch 完成之前，本任务还可能在使用
       自己的 pgd / 内核栈 / TCB。必须等 switch_done（release store）
       再销毁资源；否则 wait4 会把还在运行的退出任务连页表一起拆掉。

       调用者是 wait4 / exec 包装进程，不在 IRQ 上下文，可以 yield。
       等待期间任务 id 若变了说明槽已经被别人回收并复用（ABA），直接退出。
    */
    while (!__atomic_load_n(&task->switch_done, __ATOMIC_ACQUIRE)) {
        if (task->id != id)
            return;
        task_yield();
    }

    spin_lock_irqsave(&g_task_pool_lock, &flags);
    mine = (task->state == TASK_DEAD && task->id == id);
    if (mine)
        task->state = TASK_ALLOCATING; /* 占住, 防双重释放 */
    spin_unlock_irqrestore(&g_task_pool_lock, flags);

    if (!mine)
        return; /* 等的时候被别人收掉/复用了 */

    slot_take_and_free(idx);
}

/*
   task_stack_used — 该任务栈的高水位(字节, 含初始帧)

   从栈底往上找第一处非 TASK_STACK_MAGIC 的字节, 它到栈顶的距离就是峰值用量。
   任务还没跑过时返回 0。只用于诊断, 不要在热路径里调(O(栈大小))。
*/
size_t task_stack_used(const task_t *task)
{
    if (!task || !task->stack_base)
        return 0;
    const uint8_t *p = task->stack_base;
    for (size_t i = 0; i < TASK_STACK_SIZE; i++) {
        if (p[i] != TASK_STACK_MAGIC)
            return TASK_STACK_SIZE - i;
    }
    return 0;
}

/* 创建失败时的回滚：把刚认领的槽还回去。同样要走槽表的锁,
   否则和并发认领者之间又是一个"两个人都以为槽是空的"窗口。
*/
static void free_task_slot(task_t *task)
{
    /* 先把 files/fs/mm/signal 引用还掉；mm 销毁页表必须在池锁外。 */
    task_release_objects(task);

    uint64_t flags;
    spin_lock_irqsave(&g_task_pool_lock, &flags);
    for (uint32_t i = 0; i < TASK_MAX; i++) {
        if (&g_task_pool[i] != task)
            continue;
        task->state = TASK_ALLOCATING;
        task->stack_base = NULL;
        g_slot_occupied[i] = 0;
        break;
    }
    spin_unlock_irqrestore(&g_task_pool_lock, flags);
}

/* ── 进程级对象分配/释放（mm 基础对象 + Linux 用户 files/fs）───────── */

bool task_basic_objects_alloc(task_t *t)
{
    if (!t)
        return false;
    t->mm = mm_alloc();
    return t->mm != NULL;
}

bool task_user_objects_alloc(task_t *t)
{
    if (!t)
        return false;
    if (!t->files)
        t->files = files_alloc();
    if (!t->fs)
        t->fs = fs_alloc();
    return t->files != NULL && t->fs != NULL;
}

void task_release_objects(task_t *t)
{
    if (!t)
        return;

    /* signal_struct 可能被线程组共享，只有最后一个引用归还池槽位。 */
    task_signal_release(t);

    files_struct_t *files = t->files;
    t->files = NULL;
    files_put(files);

    fs_struct_t *fs = t->fs;
    t->fs = NULL;
    fs_put(fs);

    mm_struct_t *mm = t->mm;
    t->mm = NULL;
    mm_put(mm);
}

/* ── task_trampoline ─────────────────────────────────────── */

/*
   task_trampoline - 内核线程首次被调度时的落地点

   新内核线程的栈帧由 arch_init_task_stack 伪造, x30(LR)=task_trampoline,
   首次被调度时 arch_task_switch 的 "ret" 跳到这里。

   触发来源：其他任务主动 task_yield(), 或 timer 中断返回路径上
   sched_check_and_yield() 触发重调度。注意切换不在 ISR 内进行——
   sched_schedule() 开头断言 !in_irq_context()。

   为何必须在此显式开中断：内核线程全程在 EL1 运行, 需开中断以可被
   timer 抢占(否则会独占 CPU, 饿死其他任务)。而首次运行不经过
   sched_schedule() 末尾的 arch_irq_restore()——前驱在 arch_irq_save()
   里替它关了中断, 却没有人替它开。因此这里必须 arch_irq_enable()。

   对比：EL0 任务(用户进程)走 task_trampoline_user / arch_fork_resume_user,
   那里不显式开中断——中断由 eret 跨入 EL0 时按 SPSR 恢复。区别在于
   本函数的 entry() 在 EL1 运行, 而那两者最终下到 EL0。
*/
void task_trampoline(void)
{
    arch_irq_enable();

    task_t *cur = task_current();
    KLOG_DEBUG("[task] '%s' (id=%u) starting\n", cur->name, cur->id);

    cur->entry(cur->arg);

    /* entry 函数返回时自动退出 */
    task_exit();
}

/* ── task_trampoline_user ───────────────────────────────────── */

/*
   用户进程首次被调度时, 跳转到这里。

   注意：这是汇编函数 task_trampoline_user 的 C 存根,
   实际实现 switch.S 中。
   参数通过架构约定的 callee-saved 寄存器传递。
*/
void task_trampoline_user(void);

/* ── task_init ───────────────────────────────────────────── */

void task_init(void)
{
    /* 清空静态池 */
    for (uint32_t i = 0; i < TASK_MAX; i++) {
        g_task_pool[i].state = TASK_DEAD;
        g_slot_occupied[i] = 0;
    }

    /*
       idle 是 per-CPU 的：TCB 和栈都由 cpu.c 按 cpu_id 管(见
       cpu_idle_task_init 的注释)。BSP 的 idle 在这里建立，次级核在各自的
       cpu_secondary_bootstrap 里建立，两边走同一个函数。
    */
    cpu_t *c = cpu_current();
    cpu_idle_task_init(c);

    /* 初始化调度器, 传入本核 idle 任务 */
    sched_init(c->idle_task);

    /*
       fs_init 阶段已经过去；之后 ext4/FatFs 调用可以睡眠等待全局锁，
       不再整段关本核 IRQ。
    */
    fs_lock_enable_sleeping();

    /* 启动异步日志线程；此后 klog_write 不再整段持 IRQ-off 写 UART。 */
    klog_async_start();

    KLOG_TASK("[task] subsystem initialized, idle '%s' id=%u stack_base=%p\n", c->idle_task->name, c->idle_task->id,
              (void *)c->idle_task->stack_base);
}

/*
   task_switch_to_idle_stack - 切换到 idle 专用栈

   必须在 task_init() 返回后, 进入 idle 循环前调用。
   在 task_init() 内部切换会导致返回地址丢失。

   x86_64 特殊处理：需要保存返回地址和帧指针, 然后在新栈上恢复,
   否则函数返回时会出现 General Protection Fault。
*/
void task_switch_to_idle_stack(void)
{
    task_t *idle = cpu_current()->idle_task;
    uintptr_t new_sp = (uintptr_t)idle->stack_base + TASK_STACK_SIZE;
    KLOG_TASK("[task] switching to idle stack at 0x%lx\n", (unsigned long)new_sp);

    /*
       切到 idle 栈后永不返回：架构实现直接在 inline asm 里跳到 idle
       主循环, 跳过编译器生成的 epilogue(否则会从未初始化的新栈读
       LR/RBP 导致跳到 0)。实现见 include/arch/<arch>/cpu_impl.h。
    */
    arch_switch_to_idle_stack(new_sp);
    __builtin_unreachable();
}

/*
   task_idle_loop - idle 主循环

   由 task_switch_to_idle_stack 在切栈后直接跳入, 永不返回。
   启用中断后循环执行 task_yield + 体系结构等待指令。
*/
__attribute__((noreturn)) void task_idle_loop(void)
{
    /* idle 是内核线程, 全程在 EL1, 开中断(既为可被抢占, 也因 wfi
     需中断唤醒)。同 task_trampoline：首次进入不经过 arch_irq_restore,
     故在此显式开。
    */
    arch_irq_enable();
    for (;;) {
        task_yield();
        arch_cpu_idle_wait();
    }
}

/* ── task_set_cpu_affinity ───────────────────────────────────
   把 task 移到指定 cpu 的运行队列。供 vcpu/EL2 等不能跨核迁移的
   任务在 enqueue 后立即重新绑定。

   假设：task 当前已经被 sched_enqueue 过(在某个核的 rq 中)。
   若尚未入队(READY 之前), 可直接设置 cpu_affinity 字段后再 enqueue。
*/
void task_set_cpu_affinity(task_t *task, uint32_t cpu_id)
{
    if (!task) {
        return;
    }
    sched_dequeue(task);
    task->cpu_affinity = cpu_id;
    sched_enqueue(task);
}

/* ── process_create ─────────────────────────────────────────── */

/*
   process_create - 创建用户进程
   @name:       进程名称
   @user_entry: 用户态入口点(虚拟地址)
   @user_sp:    用户栈指针(虚拟地址)
   @priority:   优先级

   创建独立地址空间的用户进程。
*/
task_t *process_create(const char *name, uint64_t user_entry, uint64_t user_code_size, uint64_t user_sp,
                       uint8_t priority)
{
    task_t *task = task_alloc_slot();
    if (!task) {
        KLOG_ERROR("[task] process_create: no free task slots (max=%u)\n", TASK_MAX);
        return NULL;
    }
    if (!task_user_objects_alloc(task)) {
        KLOG_ERROR("[task] process_create: no free files/fs objects\n");
        free_task_slot(task);
        return NULL;
    }

    task->id = task_alloc_id();
    task->state = TASK_ALLOCATING;
    task->priority = priority;
    task->domain = TASK_DOMAIN_USER;
    task->sched_policy = TASK_SCHED_NORMAL;
    task->rt_priority = 0;
    task->rt_slice = 0;

    /* 标记为用户进程 */
    task->is_user_process = true;
    task->user_started = false;
    task->tgid = task->id;
    task->user_entry = user_entry;
    task->user_sp = user_sp;
    task->user_stack_top = user_sp;
    task->user_stack_size = USER_STACK_SIZE;
    task->fs_base = 0;
    task->ctid_ptr = 0;

    /* 创建独立的用户页表；内核映射注入在 vm_create_user_process 内部完成 */
    uint64_t pgd_phys = vm_create_user_process(user_entry, user_code_size, user_sp, task->user_stack_size);
    if (pgd_phys == 0) {
        KLOG_ERROR("[task] Failed to create user page table for '%s'\n", name);
        free_task_slot(task);
        return NULL;
    }
    task->mm->pgd = (uint64_t *)pgd_phys;
    task->mm->owns_pgd = true;
    task->user_entry = USER_CODE_BASE;
    KLOG_DEBUG("[task] Created user PGD=0x%llx for '%s'\n", pgd_phys, name);

    list_node_init(&task->run_node);
    list_node_init(&task->wait_node);

    /* 复制任务名称 */
    uint32_t i = 0;
    while (name[i] && i < (uint32_t)(TASK_NAME_LEN - 1)) {
        task->name[i] = name[i];
        i++;
    }
    task->name[i] = '\0';

    /* 使用用户进程专用的栈初始化函数(注意：使用调整后的虚拟地址) */
    task->sp =
        arch_init_user_stack(task->stack_base, TASK_STACK_SIZE, task->user_entry, user_sp, (uint64_t)task->mm->pgd);

    /* 初始化完成后才发布为 READY, 避免查找/信号路径看到半初始化 TCB。 */
    task->state = TASK_READY;

    /* 默认类（X100）在创建时定核；AI 类任务由 fork/clone 继承后落 A100 */
    task->cpu_affinity = sched_pick_class_cpu(0U);

    /* 加入就绪队列 */
    sched_enqueue(task);

    KLOG_DEBUG("[task] created user process '%s' id=%u prio=%u\n", task->name, task->id, (uint32_t)task->priority);
    KLOG_DEBUG("[task]   user_entry=0x%llx (adjusted), user_sp=0x%llx, pgd=0x%llx\n", task->user_entry, user_sp,
               (uint64_t)task->mm->pgd);

    return task;
}

/* ── task_create ─────────────────────────────────────────── */

task_t *task_create(const char *name, void (*entry)(void *), void *arg, uint8_t priority)
{
    return task_create_affinity(name, entry, arg, priority, CPU_AFFINITY_ANY);
}

/*
   task_create_internal - 所有内核域任务创建的公共实现
   （task_create_affinity / task_create_kernel_rt / task_create_vcpu 的底座）

   `cpu_affinity` 必须在入队前指定，原因如下：
   先 task_create()(内部已经 sched_enqueue, round-robin 可能挑中别的核)
   再 task_set_cpu_affinity() 有窗口 —— 如果新任务在那两步之间已经被目标核
   挑走开始执行, sched_dequeue() 就找不到它(RUNNING 的任务不在任何队列里),
   紧接着 sched_enqueue() 又把它挂到指定核的队列上, 于是同一个任务
   既在他核上运行, 又躺在指定核的运行队列里 —— 会被两个核同时执行,
   任务状态与运行队列双双被写坏。

   窗口对两种落点都存在, 只是后果不同：落在他核 = 同一任务被两个核同时跑；
   落在目标核 = 同一任务"正在跑"又"躺在自己核的队列里", 之后会被重复调度。
   实测症状(SMP=2, helper 模式下 Ctrl+] 停 guest 再重启, 约 1/2 命中)：
     CPU exception #14 at RIP=sched_schedule+0xf2  (next->state = TASK_RUNNING)
     CR2 = 0xffffffffffffffc8                      ← pick_next() 拿到野指针
*/
static uint8_t task_rt_prio_clamp(uint8_t prio)
{
    if (prio < TASK_RT_PRIO_MIN)
        return TASK_RT_PRIO_MIN;
    if (prio > TASK_RT_PRIO_MAX)
        return TASK_RT_PRIO_MAX;
    return prio;
}

static task_t *task_create_internal(const char *name, void (*entry)(void *), void *arg, uint8_t priority,
                                    uint32_t cpu_affinity, task_domain_t domain, task_sched_policy_t policy,
                                    uint8_t rt_priority)
{
    task_t *task = task_alloc_slot();
    if (!task) {
        KLOG_ERROR("[task] task_create: no free task slots (max=%u)\n", TASK_MAX);
        return NULL;
    }

    task->id = task_alloc_id();
    task->state = TASK_ALLOCATING;
    task->priority = priority;
    task->domain = (uint8_t)domain;
    task->sched_policy = (uint8_t)policy;
    task->rt_priority = (policy == TASK_SCHED_NORMAL) ? 0 : task_rt_prio_clamp(rt_priority);
    task->rt_slice = (policy == TASK_SCHED_RR) ? TASK_RR_QUANTUM_TICKS : 0;
    task->entry = entry;
    task->arg = arg;
    task->is_user_process = false;
    task->user_started = false;
    task->tgid = task->id;
    task->mm->pgd = NULL;
    task->fs_base = 0;
    task->ctid_ptr = 0;
    /* 内核线程没有 Linux 用户进程的 fd 表/cwd（files/fs 为 NULL）。 */
    task->parent_id = 0;
    task->uid = 0;
    task->euid = 0;
    task->gid = 0;
    task->egid = 0;
    task->ctty_pty_idx = -1;
    task->exit_status = 0;
    task->is_waiting = false;
    task->wait_pid = (uint32_t)-1;
    list_node_init(&task->run_node);
    list_node_init(&task->wait_node);

    /* 复制任务名称(最多 TASK_NAME_LEN-1 字节) */
    uint32_t i = 0;
    while (name[i] && i < (uint32_t)(TASK_NAME_LEN - 1)) {
        task->name[i] = name[i];
        i++;
    }
    task->name[i] = '\0';

    /* 在任务栈上构造初始切换帧, 使首次调度跳到 task_trampoline */
    task->sp = arch_init_task_stack(task->stack_base, TASK_STACK_SIZE);

    /* 初始化完成后才发布为 READY, 避免查找路径看到半初始化 TCB。 */
    task->state = TASK_READY;

    /* 入队之前定好核(见本函数上方注释：入队后再改有窗口) */
    if (cpu_affinity == CPU_AFFINITY_ANY)
        cpu_affinity = sched_pick_class_cpu(0U); /* K3: 默认落 X100；其它平台保持 ANY */
    task->cpu_affinity = cpu_affinity;

    /* 加入就绪队列, 等待调度 */
    sched_enqueue(task);

    KLOG_TASK("[task] created '%s' id=%u domain=%u policy=%u prio=%u sp=0x%lx\n", task->name, task->id,
              (uint32_t)task->domain, (uint32_t)task->sched_policy, (uint32_t)task->priority, (unsigned long)task->sp);
    return task;
}

task_t *task_create_affinity(const char *name, void (*entry)(void *), void *arg, uint8_t priority,
                             uint32_t cpu_affinity)
{
    return task_create_internal(name, entry, arg, priority, cpu_affinity, TASK_DOMAIN_KERNEL, TASK_SCHED_NORMAL, 0);
}

task_t *task_create_kernel_rt(const char *name, void (*entry)(void *), void *arg, uint8_t rt_priority,
                              uint32_t cpu_affinity)
{
    return task_create_internal(name, entry, arg, 0, cpu_affinity, TASK_DOMAIN_KERNEL, TASK_SCHED_FIFO, rt_priority);
}

task_t *task_create_vcpu(const char *name, void (*entry)(void *), void *arg, uint8_t priority, uint32_t cpu_affinity)
{
    return task_create_internal(name, entry, arg, priority, cpu_affinity, TASK_DOMAIN_VCPU, TASK_SCHED_NORMAL, 0);
}

/* ── task_yield ──────────────────────────────────────────── */

void task_yield(void)
{
    task_t *cur = task_current();

    /*
       主动 yield 的这段时间不算 syscall 内核执行时长（与 task_block 一致）。
       否则 tty 输入这类“syscall 里循环 task_yield 等待数据”会把等待时间
       算进 syscall 延迟，/proc/rtstat 的 syscall_max 会被输入等待淹没。
    */
    if (cur && cur->is_user_process && cur->sc_entry_ns != 0) {
        uint64_t now = timer_get_ns();
        if (now > cur->sc_entry_ns)
            cur->stime_ns += now - cur->sc_entry_ns;
        cur->sc_entry_ns = 0;
    }

    sched_schedule();

    if (cur && cur->is_user_process)
        cur->sc_entry_ns = timer_get_ns();
}

/* ── task_exit ───────────────────────────────────────────── */

/*
   退出流程跑在任务自己的内核栈上，不换栈。

   “已经 DEAD” ≠ “已经离开内核栈/页表/TCB”：
     notify 父进程之后，父进程可能立刻在另一颗核上 wait4 回收本任务。
     此时本任务还要执行 sched_dequeue()/sched_schedule()，arch_task_switch
     也还要在它的栈上保存上下文、并从它的页表切走。如果回收路径这时就
     vm_destroy_user_process() + 复用栈槽/TCB，就会踩到正在使用的资源。

   所以回收路径（task_reap_dead / 孤儿扫描）必须等 switch_done 置 1。
   switch_done 由 arch_task_switch 在**真正换到 next 的栈和页表之后**写入
   （release 语义），见 task.h / switch.h。

   这与 Linux 的 do_exit → schedule → finish_task_switch 是同一个思路：
   “逻辑死亡”和“栈/TCB 可以回收”是两个时刻。Linux 用 task_struct 引用
   计数 + RCU 异步完成；本内核规模小，用一次性同步等待就够了。
*/
/*
   task_exit_notify - 通用退出通知（weak）
   默认空实现；kernel/linux/syscall.c 提供强定义，处理 Linux wait4 唤醒。
*/
__attribute__((weak)) void task_exit_notify(task_t *task)
{
    (void)task;
}

void task_exit(void)
{
    task_t *cur = task_current();
    KLOG_TASK("[task] '%s' (id=%u) exiting\n", cur->name, cur->id);

    /*
       置 DEAD 要在槽表的锁里做：否则会有一个窗口 —— 别的核正好在
       task_alloc_slot 的孤儿回收扫描里读这个槽, 看到"父进程还活着",
       于是不收；而本任务马上就要变成 DEAD 的父进程。反过来也一样。
       拿锁之后, "谁是死是活"和"能不能收"就是同一个瞬间的判定了。
    */
    {
        uint64_t _pf;
        spin_lock_irqsave(&g_task_pool_lock, &_pf);
        cur->state = TASK_DEAD;
        spin_unlock_irqrestore(&g_task_pool_lock, _pf);
    }

    /* 通用退出钩子；Linux personality 提供强定义处理 wait4/zombie。 */
    task_exit_notify(cur);

    /*
     从就绪队列移除(理论上已不在队列, 因为 RUNNING 时会重入队,
     但 sched_dequeue 做了安全检查)。
    */
    sched_dequeue(cur);

    /*
     切换出去。sched_schedule 在 arch_task_switch 里把 switch_done 置 1
     之后，本任务不会再被调度，父进程才可以安全回收。
    */
    sched_schedule();

    /* 不应到达这里 */
    while (1)
        ;
}

/* ── task_current ────────────────────────────────────────── */

task_t *task_current(void)
{
    /*
     从 per-CPU 控制块读取, AP 上才能拿到正确的任务。
     cpu_current() 内部已有 NULL 回退到 g_cpus[0], 因此在 cpu_init_bsp
     之前的极早期路径也是安全的(会返回 g_cpus[0].current_task = NULL)。
    */
    return cpu_current()->current_task;
}

/* ── task_block ──────────────────────────────────────────── */

void task_block(list_t *wait_queue)
{
    task_t *cur = task_current();
    assert_always(!in_irq_context());

    /* 参数验证：wait_queue 必须是内核地址或 NULL */
    if (wait_queue && (uintptr_t)wait_queue < 0xffffffc000000000) {
        KLOG_ERROR("[task_block] FATAL: wait_queue=%p is user address!\n", wait_queue);
        KLOG_ERROR("[task_block]   task='%s' pid=%u\n", cur->name, cur->id);
        platform_panic();
    }

    /* 暂停 syscall stime 计时(阻塞期间不计入 stime) */
    if (cur->is_user_process && cur->sc_entry_ns != 0) {
        cur->stime_ns += timer_get_ns() - cur->sc_entry_ns;
        cur->sc_entry_ns = 0;
    }

    /* 设置阻塞状态 */
    cur->state = TASK_BLOCKED;

    /* 如果提供了等待队列, 将任务加入 */
    if (wait_queue) {
        list_insert_last(wait_queue, &cur->wait_node);
    }

    /* 触发调度, 切换到其他任务 */
    sched_schedule();

    /* 恢复 stime 计时(从被唤醒时刻起重新开始) */
    if (cur->is_user_process)
        cur->sc_entry_ns = timer_get_ns();
}

/* ── task_unblock ────────────────────────────────────────── */

void task_unblock(task_t *task)
{
    /*
       真正的唤醒逻辑在 sched_unblock()：它要在目标核 rq_lock 下判断
       on_cpu, 避免把「还在这颗核上跑, 只是已经置了 BLOCKED」的任务
       同时挂进运行队列(SMP 下会被另一颗核重复执行)。
    */
    sched_unblock(task);
}

/* ── task_find_by_id ─────────────────────────────────────── */
task_t *task_find_by_id(uint32_t id)
{
    for (uint32_t i = 0; i < TASK_MAX; i++) {
        if (g_slot_occupied[i] && g_task_pool[i].id == id && g_task_pool[i].state != TASK_DEAD &&
            g_task_pool[i].state != TASK_ALLOCATING)
            return &g_task_pool[i];
    }
    return NULL;
}
