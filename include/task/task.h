/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

#ifndef KERNEL_TASK_TASK_H
#define KERNEL_TASK_TASK_H

/*
   include/task/task.h — 内核任务控制块与公共 API

   设计：
    - 内核任务 + 用户进程共用 TCB；用户进程的地址空间/文件/信号见各字段注释
    - 静态任务池, 最多 TASK_MAX 个并发任务
    - 调度器 (sched.c) 每核一个就绪队列：NORMAL 轮转 + RT FIFO/RR 优先级类
    - 上下文切换由 arch_task_switch() 完成(仅保存被调用者保存寄存器)
    - 字段按“切换/调度热区 → 用户状态 → 冷数据/大数组”排列，
      并由文件末尾的 _Static_assert 锁住布局（见 docs/task_t_refactor.md）
*/

#include "types.h"
#include "list.h"
#include "linux/signal.h"  /* 信号常量/sig_action_t/signal_struct_t（Linux/POSIX 语义） */
#include "fs/process_fs.h" /* files_struct / fs_struct（fd 表与 cwd） */
#include "mm/mm_struct.h"  /* mm_struct（pgd/heap/mmap/interp/exe_path） */

/* rt_mutex 类型（PI 链只需要指针；完整定义在 task/rt_mutex.h） */
struct rt_mutex;

/* ── Task states ─────────────────────────────────────────── */
typedef enum {
    TASK_ALLOCATING = -1, /* 槽位已占用, 但 TCB 尚未完成初始化 */
    TASK_READY = 0,       /* 在就绪队列中, 等待调度 */
    TASK_RUNNING = 1,     /* 当前正在 CPU 上运行 */
    TASK_BLOCKED = 2,     /* 等待事件, 不在就绪队列中 */
    TASK_DEAD = 3,        /* 已退出, 资源待回收 */
} task_state_t;

/*
   执行域：决定任务“跑在哪里”。
   RT 是调度类，不是域 —— 内核 RT 线程 = KERNEL + FIFO/RR。
*/
typedef enum {
    TASK_DOMAIN_KERNEL = 0, /* 内核线程 */
    TASK_DOMAIN_USER,       /* 用户进程/线程 */
    TASK_DOMAIN_VCPU,       /* 宿主内核线程 + vcpu 扩展 */
} task_domain_t;

/*
   调度类。RT 优先级 1..99，数值越大越高。
   NORMAL 目前只用轮转(按入队顺序), priority 字段会记录但尚未参与排序。
*/
typedef enum {
    TASK_SCHED_NORMAL = 0,
    TASK_SCHED_FIFO,
    TASK_SCHED_RR,
} task_sched_policy_t;

#define TASK_RT_PRIO_MIN      1u
#define TASK_RT_PRIO_MAX      99u
#define TASK_RR_QUANTUM_TICKS 10u /* rt_slice 的单位是 tick；默认 10ms/tick 时约 100ms */

/* ── Configuration ───────────────────────────────────────── */
/*
   每个内核任务的栈大小。

   16 KiB 是实测选定的值：task_stack_used() 在 vCPU 任务上量到的最高水位
   约 1.7 KiB(vCPU 调用链 vmm_run_vcpu → restore/enter_guest → 退出处理 →
   MMIO 解码 → EPT 查表, 且可能嵌套宿主中断)。

   历史教训：3 VM 并发时曾出现宿主 busybox 被踩坏的故障, 一度按"vCPU 链深"
   把栈加到 32 KiB, 但仍复现；高水位读数也没有增长, 最终定位为另一处跨核
   竞态而非栈溢出。不要仅凭调用链深度就改大这个值 —— 用 task_stack_used()
   重新量(高水位打印见 vcpu_task_fn)。
*/
#define TASK_STACK_SIZE 16384u

/* 栈高水位的标记图案(见 task_stack_used) */
#define TASK_STACK_MAGIC 0xA5u
#define TASK_NAME_LEN    16u  /* 任务名最大长度(含 NUL) */
#define TASK_MAX         64u  /* 最大并发任务数(不含 idle) */
/*
   每任务 RVV 上下文缓冲区：32 个向量寄存器（K3 A100 VLEN=1024 = 128 字节/个）
   + 64 字节元数据（vlenb/vtype/vl/vstart/vcsr）。布局由
   kernel/task/riscv64/vec.S 固定，别只改这里。
*/
#define TASK_VEC_STATE_BYTES 4160u
#define TASK_CWD_LEN     128u /* 当前工作目录最大长度 */
#define TASK_EXE_LEN     128u /* 可执行文件路径最大长度 */
#define TASK_MAX_FD      256u /* 每进程最大文件描述符数 */

/*
   附加组列表 / 资源限制的数量。
   TASK_GROUPS_MAX 与 musl 的 NGROUPS(32) 对齐：LTP 的 setgroups 用例用
   "NGROUPS + 1" 当越界值，内核这边的上限必须恰好也是 32 才能返回 EINVAL。
*/
#define TASK_GROUPS_MAX   32u
#define TASK_RLIMIT_COUNT 16u

/* ── Task Control Block ──────────────────────────────────── */
typedef struct task {
    /*
       === 热区：上下文切换 / 调度 / 唤醒（前两条 cacheline）=======

       sp/state/switch_done/on_cpu/wake_pending 在每次上下文切换和跨核
       唤醒时都会读写；run_node/wait_node 由调度器和等待队列使用。
       它们必须放在结构体最前面。task_t 按 64 字节对齐、sizeof 补到
       64 的整数倍，避免相邻 TCB 落在同一条 cacheline（伪共享）。

       switch_done：本任务上一次切出时，arch_task_switch 是否已经完成
       "保存上下文 + 切换地址空间 + 换到 next 的栈"。

       调度器在切入任务时清零；三个架构的 arch_task_switch 在真正换到
       next 的栈之后置 1（release 语义）。wait4/reap 路径用它判断：
       任务虽然已经 state=DEAD，但可能还站在自己的内核栈/页表上，
       此时绝不能销毁 pgd、复用内核栈或复用 TCB。
       （Linux 用 task_struct 引用计数 + RCU 达到同样的目的；我们这里
        用一次性同步等待，见 task_reap_dead。）
    */
    uintptr_t sp;       /* 保存的内核栈指针(上下文切换时填入) */
    task_state_t state; /* 任务状态 */
    volatile uint32_t switch_done;
    uint32_t id;            /* 唯一任务 ID */
    uint32_t tgid;          /* thread group id: getpid() 返回该值 */
    uint32_t cpu_affinity;  /* 绑定 CPU：0..N-1；CPU_AFFINITY_ANY=任一 */
    uint32_t preempt_count; /* >0 时 timer 不抢占该任务 */

    /*
       preempt_schedule_depth — 本任务正在执行 sched_schedule() 的重入深度。

       必须**随任务**保存，不能放 cpu_t：trap 返回路径/ preempt_enable 在
       sched_schedule() 里切走后，这个计数要等本任务再次被调度回来才递减。
       放在 cpu_t 里会被"切走后永远不再回来"的任务永久占住 —— 典型是
       task_exit()：state 置 DEAD 后、真正 sched_schedule() 之前来一次
       timer/IPI，trap 路径接管调度把死任务切走，它不会被重新入队，
       于是 CPU 上这个计数永远是 1，后续所有 trap 抢占都被拒绝
       （症状：cyclictest 的 FIFO 任务无法抢占 NORMAL 忙循环，整机卡死）。
       Linux 里对应的 preempt_count 也是每线程（thread_info）的。
    */
    uint32_t preempt_schedule_depth;

    volatile bool on_cpu;       /* 正由某颗核执行(见下方 SMP 唤醒说明) */
    volatile bool wake_pending; /* on_cpu 期间被唤醒，切出时补入队列 */
    uint8_t priority;           /* NORMAL 优先级(0 = 最高, 255 = 最低)；目前只记录，不参与排序 */
    uint8_t domain;             /* task_domain_t */
    uint8_t sched_policy;       /* task_sched_policy_t */
    uint8_t rt_priority;        /* RT: 1..99，越大越高；NORMAL 为 0 */
    uint8_t pi_priority;        /* rt_mutex 继承优先级：0 = 无；调度取 max(base, pi) */
    uint8_t pi_waiter_prio;     /* 作为 rt_mutex 等待者排队时的优先级（PI 链用） */
    uint8_t rt_slice;           /* RR 剩余 tick 数 */
    bool is_user_process;       /* true=用户进程, false=内核任务(过渡期与 domain 并存) */
    bool user_started;          /* true=已至少进入过一次用户态 */
    bool is_waiting;            /* 正在 wait4 子进程 */
    uint8_t dumpable;           /* prctl(PR_SET_DUMPABLE) */
    uint8_t no_new_privs;       /* prctl(PR_SET_NO_NEW_PRIVS) */

    /*
       ── rt_mutex PI 链状态（由 kernel/rt/rt_mutex.c 的全局 PI 锁保护）──
       pi_blocked_on  : 本任务正在等哪把 rt_mutex（NULL = 没在等锁）
       held_rt_mutexes: 本任务当前持有的 rt_mutex（rt_mutex_t.held_node 链）
       两者与 pi_priority / pi_waiter_prio 一起构成“任务-锁-等待者”图，
       让高优先级等待者的提升能沿 owner 链一路传到最底层的持有者。
    */
    struct rt_mutex *pi_blocked_on;
    list_t held_rt_mutexes;

    list_node_t run_node;     /* 就绪队列节点 */
    list_node_t wait_node;    /* 等待队列节点(mutex/rt_mutex/completion/rt_event) */
    char name[TASK_NAME_LEN]; /* 任务名称 */
    uint8_t *stack_base;      /* 内核栈底(低地址)；idle 也有专用栈, 不为 NULL */
    void (*entry)(void *);    /* 任务入口函数 */
    void *arg;                /* 传给 entry 的参数 */
    uint64_t fs_base;         /* x86_64 TLS: IA32_FS_BASE(每次切换写 MSR) */
    uint64_t sc_entry_ns;     /* 当前 syscall 入口时间戳(0=不在 syscall) */

    /*
       ITIMER_REAL(alarm / setitimer) + 睡眠到期时刻。

       到期由 tick 驱动, 投 SIGALRM / 唤醒睡眠任务。见 kernel/time/itimer.c。
       expire_ns == 0 表示未装(与 interval 无关：一次性定时器触发后
       expire 归零, 但 interval 保留, 便于 getitimer 报告)。

       itimer_tick() 每个 tick(默认 10ms, 由 timer.tick_ms 配置)扫全池并读
       这几个字段，所以放在热区第二行，避免扫描 64 个 TCB 时每次跳过整个
       task_t。
    */
    uint64_t itimer_expire_ns;   /* 绝对到期时刻；0 = 未装 */
    uint64_t itimer_interval_ns; /* 周期；0 = 一次性 */
    uint64_t sleep_expire_ns;    /* 绝对睡眠到期时刻(0=未睡)；nanosleep / rt_worker / hrtimer 共用 */

    /* === 地址空间 / 文件表 / cwd（进程级对象）=== */
    mm_struct_t *mm;       /* pgd + heap/mmap/interp/exe_path；线程共享 */
    files_struct_t *files; /* fd 表 + FD_CLOEXEC 位图 */
    fs_struct_t *fs;       /* 当前工作目录 */

    /* === 每线程的用户执行状态 === */
    uint64_t user_entry;      /* 用户态入口点(虚拟地址) */
    uint64_t user_sp;         /* 用户栈指针(虚拟地址) */
    uint64_t user_stack_top;  /* 用户栈顶(虚拟地址) */
    uint64_t user_stack_size; /* 用户栈大小 */
    uint64_t ctid_ptr;        /* CLONE_CHILD_CLEARTID 地址 (0=无) */

    /* === CPU 时间统计 / 延迟测量 === */
    uint64_t utime_ns;     /* 用户态 CPU 时间(纳秒), task_exit 前计算 */
    uint64_t stime_ns;     /* 内核态 CPU 时间(纳秒), syscall 路径累积 */
    uint64_t create_ns;    /* 进程创建时间戳(用于 utime = wall−stime) */
    uint64_t wake_ns;      /* 被唤醒时刻；调度器切入时算 wake→run 延迟 */
    uint32_t last_run_cpu; /* 上次运行 CPU；(uint32_t)-1 = 尚未运行 */

    /* === 信号系统（处置进程级；pending/blocked 每线程）=== */
    signal_struct_t *sig;       /* NULL = 全部 SIG_DFL（懒分配） */
    uint64_t pending_sigs;      /* 待投递信号位图, bit(N-1) = 信号 N */
    uint64_t blocked_sigs;      /* 被阻塞信号位图(sigprocmask) */
    uint64_t sig_saved_blocked; /* signal 投递前保存的 blocked_sigs */
    uint32_t pgid;              /* 进程组 ID */
    uint32_t sid;               /* 会话 ID (session leader = sid == id) */
    int16_t ctty_pty_idx;       /* controlling tty PTY index, -1 if detached */
    uint64_t sig_frame_sp;      /* sigframe 在用户栈上的起始地址(rt_sigreturn) */

    /* === 身份/进程属性 === */
    uint32_t parent_id; /* 父进程 ID */
    uint32_t uid;       /* real user ID */
    uint32_t euid;      /* effective user ID */
    uint32_t gid;       /* real group ID */
    uint32_t egid;      /* effective group ID */
    /*
       附加组 / 资源限制 / 文件创建掩码 / prctl 状态。

       这些是 Linux 进程属性：fork 继承（pdeathsig、robust_list 例外），
       exec 保留（robust_list 会被 reset）。见 clone_handler / task_execve。
    */
    uint32_t umask;         /* 文件创建掩码(Linux 默认 0022) */
    int32_t ngroups;        /* groups[] 中有效项数 */
    uint64_t pdeathsig;     /* prctl(PR_SET_PDEATHSIG) 的信号号 */
    uint64_t robust_list;   /* set_robust_list 的用户指针 */
    uint64_t affinity_mask; /* sched_setaffinity 的 CPU 掩码 */
    uint32_t personality;   /* personality(2) 的 persona 位 */
    int exit_status;        /* 退出状态(wait4 使用) */
    int exit_signal;        /* 被信号杀死时的信号号(0=正常退出) */
    uint32_t wait_pid;      /* 等待的子进程 PID(-1=任意) */

    /*
       执行类：0 = 默认（K3 上 = X100 0–7），1 = A100（8–15）。
       调度器只在入队/唤醒时按它选核，**不迁移正在运行的任务**；
       用户态通过 /proc/set_ai_thread 写入（vendor HMP 同名接口）。
    */
    uint8_t exec_class;

    /* idle 任务：绑定本核，绝不参与执行类选核（否则会把 idle 挪走） */
    bool is_idle;

    /*
       RVV 用户态上下文（riscv64；其它架构 vec_state 恒为 NULL）。
       vec_state 指向 task.c 里的静态池，按 TCB 槽位分配；vec_len 是保存
       时的 vlenb，vec_valid=1 表示缓冲区里有一份可恢复的寄存器快照。
       只有 TASK_DOMAIN_USER 任务参与保存/恢复，内核线程不碰向量。
    */
    void *vec_state;    /* TASK_VEC_STATE_BYTES 字节，64 字节对齐 */
    uint32_t vec_len;   /* 保存时的 vlenb（0 = 从未保存） */
    uint8_t vec_valid;  /* 1 = vec_state 里有有效快照 */

    /* === 大数组/冷数据：放到结构体尾部，别挤占热区 === */
    uint32_t groups[TASK_GROUPS_MAX];       /* 附加组列表(getgroups/setgroups) */
    uint64_t rlimit_cur[TASK_RLIMIT_COUNT]; /* getrlimit/setrlimit: 软限制 */
    uint64_t rlimit_max[TASK_RLIMIT_COUNT]; /* getrlimit/setrlimit: 硬限制 */
} __attribute__((aligned(64))) task_t;

/* 进程级对象池与 TCB 的尺寸常量必须一致（防止两处各改一个）。 */
_Static_assert(FILES_FD_MAX == TASK_MAX_FD, "process_fs.h 与 task.h 的 fd 上限不一致");
_Static_assert(FS_CWD_MAX == TASK_CWD_LEN, "process_fs.h 与 task.h 的 cwd 长度不一致");
_Static_assert(MM_EXE_PATH_LEN == TASK_EXE_LEN, "mm_struct.h 与 task.h 的 exe 路径长度不一致");

/* CLONE_THREAD 创建的任务：tgid 指向线程组首线程；exec 后 tgid 恢复为自身 id。 */
static inline bool task_is_thread(const task_t *t)
{
    return t && t->tgid != t->id;
}

/*
   task_is_live_user - 扫描任务池时，能否安全读取该任务的用户态字段

   不能只判断 state != TASK_DEAD：回收路径 task_reap_dead() 先在池锁内
   把 state 改成 TASK_ALLOCATING，随后 slot_take_and_free() 在锁外
   task_release_objects() 把 mm 置 NULL，而 g_slot_occupied[] 要到更后面
   才清零。中间这窗口里"槽还在 + 不是 DEAD + mm 已为 NULL"同时成立，
   于是 task->mm->pgd 会读到 NULL+8(mm_struct 里 pgd 的偏移正好是 8)。
   创建失败回滚(free_task_slot)同样是先释放对象再清槽。

   mm 非空是最后一道保险：任何扫描都别假设 is_user_process 为真就一定有 mm。
*/
static inline bool task_is_live_user(const task_t *t)
{
    return t && t->is_user_process && t->mm && t->state != TASK_DEAD && t->state != TASK_ALLOCATING;
}

/* 是否 RT 调度类（FIFO/RR）。 */
static inline bool task_is_rt(const task_t *t)
{
    return t && t->sched_policy != TASK_SCHED_NORMAL;
}

/*
   调度器用的“有效 RT 属性”：基础 RT 调度类，或被 rt_mutex 临时提升的
   NORMAL 任务。pi_priority 只由 sched_set_pi_boost() 写。
*/
static inline bool task_sched_is_rt(const task_t *t)
{
    return t && (t->sched_policy != TASK_SCHED_NORMAL || t->pi_priority != 0);
}

static inline uint8_t task_effective_rt_prio(const task_t *t)
{
    uint8_t p = 0;

    if (!t)
        return 0;
    if (t->sched_policy != TASK_SCHED_NORMAL) {
        p = t->rt_priority;
        if (p < TASK_RT_PRIO_MIN)
            p = TASK_RT_PRIO_MIN;
        if (p > TASK_RT_PRIO_MAX)
            p = TASK_RT_PRIO_MAX;
    }
    if (t->pi_priority > p)
        p = t->pi_priority;
    return p;
}

/*
   布局约束：task_t 必须独占 cacheline，且热字段必须落在首条 cacheline。

   没有这两条断言时，一个字段被挪到尾部编译器不会报错；而相邻 TCB
   共用一条 cacheline 引起的跨核弹跳，靠功能测试也测不出来。
*/
_Static_assert(sizeof(task_t) % 64 == 0, "task_t 必须按 cacheline 补齐，避免相邻 TCB 伪共享");
_Static_assert(offsetof(task_t, sp) < 64, "sp 属于切换热路径");
_Static_assert(offsetof(task_t, state) < 64, "state 属于调度热路径");
_Static_assert(offsetof(task_t, switch_done) < 64, "switch_done 属于退出/回收热路径");
_Static_assert(offsetof(task_t, on_cpu) < 64, "on_cpu 属于唤醒热路径");
_Static_assert(offsetof(task_t, wake_pending) < 64, "wake_pending 属于唤醒热路径");

/* ── SMP 调度亲和性 ──────────────────────────────────────────── */
/* "任一核"哨兵值； sched_enqueue 看到后会用 round-robin 选目标。 */
#define CPU_AFFINITY_ANY ((uint32_t)-1)

/*
   task_set_cpu_affinity - 将任务迁移到指定逻辑 CPU
   @task:    目标任务(仅允许在任务还未开始运行, 还在某核
             run_queue 的状态下调用；如从 task_create 返回后,
             任务首次被 schedule 之前)
   @cpu_id:  目标逻辑 CPU 槽位(0..CONFIG_SMP_CPUS-1，且必须 online)或 CPU_AFFINITY_ANY

   原子地从当前所在核 rq 中取出(若仍在队)并重新入队到目标核。

   VCPU 任务创建时已按 (slot + vcpu_id) % g_num_cpus 摊到各核；不要
   在运行中迁移它们：per-CPU 虚拟化状态(GICH list regs / vtimer / VMCS)
   尚未跨核迁移。
*/
void task_set_cpu_affinity(task_t *task, uint32_t cpu_id);

/*
   task_stack_used — 该任务内核栈的高水位(字节)

   任务的栈在创建时被刷成 TASK_STACK_MAGIC, 这里从栈底往上找第一处非图案的
   字节, 量出峰值用量。只用于诊断(O(栈大小), 别放热路径)。
   用途：定 TASK_STACK_SIZE。栈是静态数组挨着放的, 溢出先踩坏邻居任务,
   所以"崩没崩"不可靠, 这个数字可靠。
*/
size_t task_stack_used(const task_t *task);

/* ── Public API ──────────────────────────────────────────── */

/*
   task_init - 初始化任务子系统

   将当前执行上下文(boot 线程)注册为 idle 任务,
   并初始化调度器。必须在调用其他 task_* 函数前调用。
*/
void task_init(void);

/*
   task_switch_to_idle_stack - 切换到 idle 专用栈并进入 idle 循环

   必须在 task_init() 返回后调用。切换栈后永不返回, 直接进入
   idle 主循环(task_yield + wfi/wfe/hlt)。
   这样可以避免切栈后走 C 函数 epilogue 时从未初始化的新栈读 LR/RBP
   导致跳到 0(ELR=0 异常)。
   防止频繁中断导致 boot 栈溢出。
*/
void task_switch_to_idle_stack(void) __attribute__((noreturn));

/*
   task_create - 创建内核任务
   @name:     任务名称(最长 TASK_NAME_LEN-1 字节)
   @entry:    任务入口函数
   @arg:      传给 entry 的参数
   @priority: 优先级(0 = 最高, 255 = 最低)；NORMAL 队列目前按轮转，不按它排序

   成功返回 task_t*, 任务池已满时返回 NULL。
   新任务立即加入就绪队列, 下次调度时开始运行。
*/
task_t *task_create(const char *name, void (*entry)(void *), void *arg, uint8_t priority);

/*
   task_create_affinity - 创建内核任务并在入队前指定它跑在哪颗核上
   @cpu_affinity: 目标逻辑 CPU 槽位(0..CONFIG_SMP_CPUS-1，且必须 online)或 CPU_AFFINITY_ANY

   需要把任务钉在某个核上的调用者(vcpu 就是)必须用这个, 而不是
   task_create() + task_set_cpu_affinity()：后者有窗口 —— 新任务可能在两次
   调用之间就被别的核挑走执行, 于是既在跑又被塞进指定核的队列,
   会被两个核同时执行(详见 task.c 里 task_create_affinity 的注释)。
*/
task_t *task_create_affinity(const char *name, void (*entry)(void *), void *arg, uint8_t priority,
                             uint32_t cpu_affinity);

/*
   task_create_kernel_rt - 创建内核 RT 线程（KERNEL + SCHED_FIFO）

   @rt_priority: 1..99，越大优先级越高
   @cpu_affinity: 目标 CPU 或 CPU_AFFINITY_ANY

   RT 线程不经过 Linux syscall 层；需要数据交互时使用预分配共享内存、
   RT mutex、timer 或中断/门铃。
*/
task_t *task_create_kernel_rt(const char *name, void (*entry)(void *), void *arg, uint8_t rt_priority,
                              uint32_t cpu_affinity);

/*
   task_create_vcpu - 创建 vCPU 线程（VCPU 域，宿主侧 mm == NULL 语义）

   vCPU 状态/上下文由调用方通过 @arg 传入（通常是 struct vcpu *）。
*/
task_t *task_create_vcpu(const char *name, void (*entry)(void *), void *arg, uint8_t priority, uint32_t cpu_affinity);

/*
   process_create - 创建用户进程
   @name:       进程名称(最长 TASK_NAME_LEN-1 字节)
   @user_entry: 用户态入口点(虚拟地址)
   @user_sp:    用户栈指针(虚拟地址)
   @priority:   优先级(0 = 最高, 255 = 最低)；NORMAL 队列目前按轮转，不按它排序

   成功返回 task_t*, 任务池已满时返回 NULL。
   新进程立即加入就绪队列, 首次调度时跳转到用户态执行。

   注意：当前版本使用共享内核页表, 后续扩展为独立地址空间。
*/
task_t *process_create(const char *name, uint64_t user_entry, uint64_t user_code_size, uint64_t user_sp,
                       uint8_t priority);

/*
   task_yield - 主动让出 CPU

   调用者进入就绪队列尾部, 调度器切换到下一个就绪任务。
*/
void task_yield(void);

/*
   task_exit - 终止当前任务(调用后不会返回)

   将任务标记为 DEAD, 从就绪队列移除, 回收栈,
   然后切换到下一个任务。
*/
void task_exit(void) __attribute__((noreturn));

/*
   task_reap_dead - 回收已退出任务的延迟释放资源
   @task: state 必须为 TASK_DEAD 的任务

   只能在该任务已经离开 CPU 后调用。会释放独立用户页表/用户物理页和静态任务槽。
*/
void task_reap_dead(task_t *task);

/*
   task_alloc_slot - 认领一个空闲任务槽(已清零, 栈已刷图案)

   返回的 TCB 里 state = TASK_ALLOCATING, cpu_affinity = CPU_AFFINITY_ANY,
   stack_base 指向本槽的静态栈。调用方拿到的是一块干净 TCB ——
   以前 fork 路径自己抄了一份认领循环且不清零, 于是子进程继承了上一个
   占位者的残值(cpu_affinity / preempt_count)。

   失败(池满)返回 NULL；池满时会先回收一轮"没人会再来 wait"的僵尸槽。
*/
task_t *task_alloc_slot(void);

/*
   task_basic_objects_alloc - 为 TCB 分配 mm（静态池，引用计数 1）
   @t: 目标任务

   所有任务（含内核线程、vCPU、idle）都有一份 mm 占位；files/fs 不在这里分配。
*/
bool task_basic_objects_alloc(task_t *t);

/*
   task_user_objects_alloc - 为 Linux 用户进程分配 files/fs
   @t: 目标任务

   只给需要 fd 表/cwd 的用户进程调用；内核线程、RT worker、vCPU 不分配。
   失败时调用方负责 task_release_objects()。
*/
bool task_user_objects_alloc(task_t *t);

/*
   task_exit_notify - 任务退出通知（weak hook）
   @task: 刚置为 TASK_DEAD 的任务

   通用 task 层只负责置 DEAD；wait4/zombie 等语义由 personality 提供强定义
   （见 kernel/linux/syscall.c 的 task_exit_notify）。
*/
void task_exit_notify(task_t *task);

/*
   task_release_objects - 归还 signal/files/fs/mm 引用

   TCB 回收（slot_take_and_free）和 clone 失败路径调用。mm 的最后一个
   引用会在这里销毁用户页表，所以必须在池锁外调用。
*/
void task_release_objects(task_t *t);

/*
   task_alloc_id - 原子分配一个任务 id

   裸的 `g_task_id_cnt++` 在两核同时 fork 时会撞 id —— 而 wait4, 信号,
   /proc 全靠 id 找人。
*/
uint32_t task_alloc_id(void);

/*
   task_current - 返回当前正在运行的任务指针
*/
task_t *task_current(void);

#if ARCH_RISCV64
/*
   RISC-V 向量（RVV）上下文，实现见 kernel/task/riscv64/vec.c

   riscv_vec_probe() 在 BSP/次级核初始化时调用：打开 sstatus.VS 并返回
   vlenb（0 = 本核没有 V）。riscv_vec_switch() 只在 sched_schedule() 的
   切换点调用；riscv_vec_reset() 给 execve 成功后清空旧映像的向量状态。
*/
uint64_t riscv_vec_probe(void);
void riscv_vec_switch(task_t *prev, task_t *next);
void riscv_vec_reset(void);
#endif

/*
   task_block - 阻塞当前任务
   @wait_queue: 等待队列；NULL 表示只阻塞、不挂任何队列

   将当前任务设置为 BLOCKED 状态, 并触发调度。
   如果 wait_queue 非 NULL, 将任务加入该队列。
*/
void task_block(list_t *wait_queue);

/*
   task_unblock - 唤醒一个被阻塞的任务
   @task: 要唤醒的任务

   将任务从 BLOCKED 状态改为 READY, 并加入就绪队列。
   如果任务在等待队列中, 调用者应先将其从等待队列移除。
*/
void task_unblock(task_t *task);

/*
   task_kick - 让正在某颗核上运行的任务重新进入调度

   只对 TASK_RUNNING 的任务有效：向它所在的核发一个 resched IPI。
   用途：跨核停止 vCPU(vm_request_stop), 以及「有更高优先级的活
   要它立刻处理」的场景。任务不在运行时由 task_unblock()/completion 负责。
*/
void task_kick(task_t *task);

/*
   task_find_by_id - 按 ID 查找非 DEAD 任务
   @id: 任务 ID
   返回 task_t* 或 NULL
*/
task_t *task_find_by_id(uint32_t id);

#endif /* KERNEL_TASK_TASK_H */
