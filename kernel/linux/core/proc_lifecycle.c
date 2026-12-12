/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   core/proc_lifecycle.c - 进程/线程生命周期 syscall

   从 kernel/linux/syscall.c 抽出, 覆盖：
     exit / exit_group        → sys_exit() + exit_handler()
     clone (fork + thread)    → clone_handler()
     execve                   → sys_execve() + execve_handler()
     wait4 / waitid           → wait_handler()

   sys_exit / sys_execve 在 syscall.h 中已有 public 声明。
*/
#include "linux/syscall.h"
#include "linux/syscall_internal.h"
#include "linux/fs/fd/fd_pool.h"
#include "linux/fs/path/path.h"
#include "linux/core/futex.h"
#include "linux/fs/char/pipe.h"
#include "linux/net/ksocket.h"
#include "linux/fs/char/pty.h"
#include "linux/exec/elf_loader.h"
#include "task/task.h"
#include "linux/signal.h"
#include "task/sched.h"
#include "task/switch.h"
#include "mm/user_layout.h"
#include "mm/mm_vm.h"
#include "mm/pmm.h"
#include "mm/kmalloc.h"
#include "mm/vm_user.h"
#include "string.h"
#include "klog.h"
#include "arch.h"
#include "syscall_abi.h"
#include "list.h"
#include "mm/shared_page.h"
#include <ext4.h>
#if ARCH_RISCV64
#include "arch/riscv64/satp_utils.h"
#endif
#if ARCH_X86_64
#include "arch/x86_64/mmu.h"
#endif

/* MAP_SHARED fork helpers: check/set NOFREE PTE bit per architecture */
#if ARCH_RISCV64
#define CLONE_CHECK_SHARED(pgd, va, out) \
    do { \
        uint64_t _pte = mm_vm_get_pte(pgd, va); \
        (out) = ((_pte & RV_PTE_NOFREE) != 0); \
    } while (0)
#define CLONE_MARK_NOFREE(pgd, va) \
    do { \
        uint64_t *_p = rv_walk_l0_pte(pgd, va, false); \
        if (_p) \
            *_p |= RV_PTE_NOFREE; \
    } while (0)
#elif ARCH_X86_64
#define CLONE_CHECK_SHARED(pgd, va, out) \
    do { \
        uint64_t *_p = x86_walk_pt(pgd, va, false); \
        (out) = (_p && (*_p & PTE_NOFREE)); \
    } while (0)
#define CLONE_MARK_NOFREE(pgd, va) \
    do { \
        uint64_t *_p = x86_walk_pt(pgd, va, false); \
        if (_p) \
            *_p |= PTE_NOFREE; \
    } while (0)
#elif ARCH_AARCH64
#define CLONE_CHECK_SHARED(pgd, va, out) \
    do { \
        uint64_t _raw = memory_get_pte_raw(pgd, va); \
        (out) = ((_raw & PTE_NOFREE) != 0); \
    } while (0)
#define CLONE_MARK_NOFREE(pgd, va) \
    do { \
        memory_set_pte_nofree(pgd, va); \
    } while (0)
#endif

/*
   PTE_KEEP(设备缓冲：ION / dma-buf)在 fork 时的处理。

   认不出来会怎样：下面的 "共享页" 判断只看 NOFREE, KEEP 页会被当成普通
   私有页复制一份给子进程 —— 内存是安全的(各释放各的), 但语义是错的：
   父子从此看着两块不同的内存, 而 NPU 缓冲区的语义是"同一块"。
   这种错误不会崩, 只会让结果对不上, 事后极难定位。

   与 NOFREE 的关键差别：不调 shared_page_ref。KEEP 页归句柄所有,
   父子都只是映射者, 谁 unmap 都不释放(见 include/arch/aarch64/mmu.h 的说明)。
*/
#if ARCH_RISCV64
#define CLONE_CHECK_KEEP(pgd, va, out) \
    do { \
        uint64_t _pte = mm_vm_get_pte(pgd, va); \
        (out) = ((_pte & RV_PTE_KEEP) != 0); \
    } while (0)
#elif ARCH_X86_64
#define CLONE_CHECK_KEEP(pgd, va, out) \
    do { \
        uint64_t *_p = x86_walk_pt(pgd, va, false); \
        (out) = (_p && (*_p & PTE_KEEP)); \
    } while (0)
#elif ARCH_AARCH64
#define CLONE_CHECK_KEEP(pgd, va, out) \
    do { \
        uint64_t _raw = memory_get_pte_raw(pgd, va); \
        (out) = ((_raw & PTE_KEEP) != 0); \
    } while (0)
#endif
/* 打标这一步三个架构统一 —— mm_vm_set_pte_keep 在各自的 mm_vm.h 里 */
#define CLONE_MARK_KEEP(pgd, va) mm_vm_set_pte_keep(pgd, va)

/* 任务池(定义在 kernel/task/task.c) */
extern task_t g_task_pool[TASK_MAX];
extern bool g_slot_occupied[TASK_MAX];
extern uint8_t g_task_stacks[TASK_MAX][TASK_STACK_SIZE];
extern uint32_t g_task_id_cnt;

/*
    execve 的 argv/envp 拷贝缓冲。

    以前是 per-CPU 静态数组（char [CPU][ARGC][256]），同时带来两个问题：
      1. 每条参数被静默截断到 255 字节 —— `/bin/sh -c "gcc ..."` 的整条
         命令行是一个参数，uWSGI 的编译命令约 6 KiB，截断后 gcc 只看到
         半条 "-DUWSGI_..." 参数，报 "no input files"；
      2. 缓冲被同一个 CPU 上先后两个 execve 共享。A 进程刚把参数拷进来，
         在 ELF 装载/文件 I/O 期间让出 CPU，B 进程的 execve 把同一块
         缓冲覆盖掉；A 最终拿到 B 的 argv（表现为 `/bin/gcc --version |
         /bin/head -1` 里 gcc 收到 argv[0]="head"、argv[1]="-1"）。

    现在改成每次 execve 临时 kmalloc 一块，elf_setup_stack 把字符串写进
    新用户栈之后立刻释放。不同任务/不同 CPU 之间不再有任何共享。
*/
#define EXEC_ARG_BUF_SIZE (64 * 1024)
#define EXEC_ENV_BUF_SIZE (32 * 1024)

#define EXEC_MAX_ARGC 512
#define EXEC_MAX_ENVC 128

/* 与 kernel/linux/fs/path/path.c 的 USER_PTR_LIMIT 一致，用于避免
   copy_string_from_user() 的整段范围检查在字符串贴近用户地址上限时误判。 */
#define EXEC_USER_LIMIT 0x80000000ULL

/*
   把用户空间的 argv/envp 向量拷进本次 execve 私有的连续字符串缓冲。

   返回 0 成功，负 errno（-EFAULT / -E2BIG）失败。每条字符串不再有独立的
   长度上限；`store_used` 只受总缓冲大小约束。这样 `/bin/sh -c "gcc ..."`
   里那条几 KiB 的命令行能完整传下去。
*/
static int exec_copy_vector(char **uvec, int maxc, char *store, size_t store_size, char **ptrs, int *out_n)
{
    size_t used = 0;
    int n = 0;

    while (n < maxc) {
        char *uarg = NULL;
        if (copy_from_user_bytes(&uvec[n], &uarg, sizeof(uarg)) < 0) {
            task_t *ct = task_current();
            KLOG_WARN("[exec] EFAULT vec n=%d ptr=%p pid=%u name='%s' pte=0x%llx\n", n, (void *)&uvec[n],
                      ct ? ct->id : 0, ct ? ct->name : "?",
                      (unsigned long long)(ct && ct->mm
                                               ? mm_vm_get_paddr(ct->mm->pgd, (uint64_t)&uvec[n] & ~(PAGE_SIZE - 1U))
                                               : 0));
            return -EFAULT;
        }
        if (!uarg)
            break;

        /* 至少留 1 字节字符 + 1 字节 NUL。 */
        if (store_size < used + 2)
            return -E2BIG;

        size_t cap = store_size - used;
        uint64_t uroom = EXEC_USER_LIMIT - (uint64_t)(uintptr_t)uarg;
        if (uroom < 2)
            return -EFAULT;
        if (cap > uroom)
            cap = (size_t)uroom;

        int len = copy_string_from_user(uarg, store + used, (int)cap);
        if (len < 0) {
            KLOG_WARN("[exec] EFAULT str n=%d uarg=%p\n", n, (void *)uarg);
            return -EFAULT;
        }

        /*
           copy_string_from_user 在 cap-1 处无论"刚好结束"还是"被截断"都
           返回 cap-1。多读一个字节区分：不是 NUL 就是缓冲不够。
        */
        if ((size_t)len == cap - 1) {
            char c = 0;
            if (copy_from_user_bytes(uarg + len, &c, 1) < 0)
                return -EFAULT;
            if (c != '\0')
                return -E2BIG;
        }

        ptrs[n++] = store + used;
        used += (size_t)len + 1;
    }

    /* 参数数量超过 maxc：Linux 返回 E2BIG，不能静默丢弃。 */
    if (n == maxc) {
        char *extra = NULL;
        if (copy_from_user_bytes(&uvec[n], &extra, sizeof(extra)) < 0)
            return -EFAULT;
        if (extra)
            return -E2BIG;
    }

    ptrs[n] = NULL;
    *out_n = n;
    return 0;
}

/* ───────────────────────────────────────────────────────────────
    sys_exit
   ───────────────────────────────────────────────────────────────
*/
void sys_exit(int status)
{
    task_t *current = task_current();

    KLOG_SYSCALL("[syscall] process '%s' (id=%u) exiting with status %d\n", current->name, current->id, status);

    current->exit_status = status;

    /* CLONE_CHILD_CLEARTID: 清零 tid 并唤醒 pthread_join 等待者 */
    if (current->ctid_ptr) {
        *(volatile uint32_t *)current->ctid_ptr = 0;
        futex_do_wake(current->ctid_ptr, 0x7fffffff);
    }

    /* CLONE_VM/CLONE_FILES threads share fd objects with the process. */
    if (!task_is_thread(current)) {
        for (int _fd = 0; _fd < (int)TASK_MAX_FD; _fd++) {
            /* 摘表项要原子：进程退出时可能还有别的线程在 close 同一个 fd,
               两边都拿到同一个 idx 就会把同一个槽归还两次。
            */
            int _idx = task_take_fd(current, _fd);
            if (_idx < 0 || _idx >= FD_POOL_SIZE)
                continue;
            fd_obj_close(_idx);
            fd_pool_free(_idx);
        }
    }

    /*
       prctl(PR_SET_PDEATHSIG)：父进程退出时给仍然存活的子进程投递信号。
       Linux 的语义是"父线程死亡"，所以 is_thread 的父任务退出也要发。
    */
    for (uint32_t _i = 0; _i < TASK_MAX; _i++) {
        if (!g_slot_occupied[_i])
            continue;
        task_t *t = &g_task_pool[_i];
        if (t == current || !t->is_user_process || t->pdeathsig == 0)
            continue;
        if (t->state == TASK_DEAD || t->state == TASK_ALLOCATING)
            continue;
        if (t->parent_id != current->id)
            continue;

        task_send_signal(t, (int)t->pdeathsig);
        /* 被阻塞的子进程要能醒来看见信号（默认动作通常是终止） */
        if (t->state == TASK_BLOCKED)
            task_unblock(t);
    }

    /* 在退出前计算 utime： wall_time − stime */
    if (current->is_user_process) {
        uint64_t _now = kernel_get_ns();
        if (current->sc_entry_ns != 0) {
            current->stime_ns += _now - current->sc_entry_ns;
            current->sc_entry_ns = 0;
        }
        if (current->create_ns != 0) {
            uint64_t _wall = _now - current->create_ns;
            current->utime_ns = (_wall > current->stime_ns) ? _wall - current->stime_ns : 0;
        }
    }

    task_exit();

    /* 不应该到达这里 */
    while (1)
        ;
}

void exit_handler(uint64_t regs[6])
{
    sys_exit((int)regs[0]);
}

void exit_group_handler(uint64_t regs[6])
{
    task_t *current = task_current();
    uint32_t tgid = current->tgid ? current->tgid : current->id;

    for (uint32_t i = 0; i < TASK_MAX; i++) {
        task_t *t = &g_task_pool[i];
        if (!g_slot_occupied[i] || t == current)
            continue;
        if (t->state == TASK_DEAD || t->state == TASK_ALLOCATING)
            continue;
        if (!t->is_user_process)
            continue;
        if ((t->tgid ? t->tgid : t->id) != tgid)
            continue;
        t->exit_status = (int)regs[0];
        /*
           不能直接写 state = DEAD 再 sched_dequeue：兄弟线程可能正在
           自己的 sched_schedule() 里，DEAD 会被覆盖回 RUNNING（LTP
           exit_group01 的偶发失败）。sched_kill_task 在目标核 rq_lock
           下完成摘链和置 DEAD，并 kick 正在运行的目标核。
        */
        sched_kill_task(t);
    }

    sys_exit((int)regs[0]);
}

/* ───────────────────────────────────────────────────────────────
    sys_execve
   ───────────────────────────────────────────────────────────────
*/
/*
   path_is_user 区分两种调用者：
     - sys_execve()：pathname 来自用户态（execve/自定义 SYS_EXECVE），
       必须走 copy_string_from_user；
     - sys_execve_kernel()：pathname 已在内核里（execveat_handler 用
       resolve_path 解析出的 abs_path），**不能**再当用户指针拷。
       以前这里一律 copy_string_from_user，于是 execveat/fexecve 永远
       EFAULT（内核栈地址被 user_range_ok 拒掉）；dropbear 每个 session
       子进程的 fexecve() 都中招。
*/
static int64_t execve_common(const char *pathname, bool path_is_user, char **argv, char **envp, trap_frame_t *frame)
{
    if (pathname == NULL)
        return -1;

    KLOG_SYSCALL("[syscall] execve called\n");

    task_t *current = task_current();
    char *arg_store = NULL;
    char *env_store = NULL;
    char **arg_ptrs = NULL;
    char **env_ptrs = NULL;
    char **kern_argv = NULL;
    char **kern_envp = NULL;
    int rc = 0;

    /*
       argv/envp 的字符串和指针数组都是本次 execve 私有的（动态分配），
       不能再用 per-CPU 静态缓冲：同 CPU 上两个 execve 并发时，后者会在
       前者装载 ELF 让出 CPU 期间覆盖前者已拷好的参数。
    */
    if (argv) {
        arg_store = kmalloc(EXEC_ARG_BUF_SIZE);
        arg_ptrs = kmalloc((EXEC_MAX_ARGC + 1) * sizeof(char *));
        if (!arg_store || !arg_ptrs) {
            rc = -ENOMEM;
            goto out;
        }

        int n = 0;
        rc = exec_copy_vector(argv, EXEC_MAX_ARGC, arg_store, EXEC_ARG_BUF_SIZE, arg_ptrs, &n);
        if (rc < 0) {
            KLOG_WARN("[exec] argv EFAULT rc=%d argv=%p base=0x%llx next=0x%llx stack=0x%llx-0x%llx\n", rc,
                      (void *)argv, (unsigned long long)current->mm->mmap_base,
                      (unsigned long long)current->mm->mmap_next,
                      (unsigned long long)(current->user_stack_top - current->user_stack_size),
                      (unsigned long long)current->user_stack_top);
            goto out;
        }
        kern_argv = arg_ptrs;
        KLOG_SYSCALL("[execve] path=%p argc=%d argv0=%s\n", (void *)pathname, n, n > 0 ? arg_ptrs[0] : "");
    }

    /* envp 也必须从用户空间拷进来；以前直接传 NULL，子进程拿不到任何环境变量 */
    if (envp) {
        env_store = kmalloc(EXEC_ENV_BUF_SIZE);
        env_ptrs = kmalloc((EXEC_MAX_ENVC + 1) * sizeof(char *));
        if (!env_store || !env_ptrs) {
            rc = -ENOMEM;
            goto out;
        }

        int n = 0;
        rc = exec_copy_vector(envp, EXEC_MAX_ENVC, env_store, EXEC_ENV_BUF_SIZE, env_ptrs, &n);
        if (rc < 0) {
            KLOG_WARN("[exec] envp EFAULT rc=%d envp=%p\n", rc, (void *)envp);
            goto out;
        }
        kern_envp = env_ptrs;
    }

    /* 将相对路径转为绝对路径。pathname 来自用户态，必须先安全拷进内核；
       resolve_path() 会直接解引用它，坏指针否则就是内核 #PF。 */
    char kpath[512];
    char abs_path[512];
    if (!path_is_user) {
        /* 已经是内核指针（execveat 的 abs_path）：直接长度检查后拷贝 */
        size_t n = strlen(pathname);
        if (n == 0 || n >= sizeof(kpath))
            return -ENAMETOOLONG;
        memcpy(kpath, pathname, n + 1);
    } else if (copy_string_from_user(pathname, kpath, (int)sizeof(kpath)) < 0) {
        KLOG_WARN("[exec] pathname EFAULT pid=%u tgid=%u ppid=%u name='%s' path=%p from_user=%d ip=0x%llx sp=0x%llx "
                  "usp=0x%llx pte=0x%llx base=0x%llx next=0x%llx stack=0x%llx-0x%llx\n",
                  current->id, current->tgid, current->parent_id, current->name, (void *)pathname,
                  arch_trap_frame_from_user(frame) ? 1 : 0, (unsigned long long)syscall_abi_ip(frame),
                  (unsigned long long)syscall_abi_user_sp(frame), (unsigned long long)current->user_sp,
                  (unsigned long long)mm_vm_get_paddr(phys_to_virt((uint64_t)current->mm->pgd),
                                                      (uint64_t)pathname & ~(PAGE_SIZE - 1U)),
                  (unsigned long long)current->mm->mmap_base, (unsigned long long)current->mm->mmap_next,
                  (unsigned long long)(current->user_stack_top - current->user_stack_size),
                  (unsigned long long)current->user_stack_top);
        return -EFAULT;
    }
    resolve_path(current->fs->cwd, kpath, abs_path, (int)sizeof(abs_path));

    /*
       成功时当前进程已被原地替换成新程序(PID 不变), 返回 0;
       调用方的 syscall 返回路径会把控制权交给新入口。
       失败时旧映像不变, 返回负错误码。
    */
    rc = elf_loader_load_from_file(abs_path, kern_argv, kern_envp, frame);

out:
    if (arg_store)
        kfree(arg_store);
    if (arg_ptrs)
        kfree(arg_ptrs);
    if (env_store)
        kfree(env_store);
    if (env_ptrs)
        kfree(env_ptrs);
    return rc;
}

int64_t sys_execve(const char *pathname, char **argv, char **envp, trap_frame_t *frame)
{
    return execve_common(pathname, true, argv, envp, frame);
}

int64_t sys_execve_kernel(const char *pathname, char **argv, char **envp, trap_frame_t *frame)
{
    return execve_common(pathname, false, argv, envp, frame);
}

void execve_handler(uint64_t regs[6], trap_frame_t *frame)
{
    const char *pathname = (const char *)regs[0];
    char **argv = (char **)regs[1];
    char **envp = (char **)regs[2];
    regs[0] = sys_execve(pathname, argv, envp, frame);
}

/*
   execveat(dirfd, pathname, argv, envp, flags)

   aarch64/riscv64 上是 syscall 281，x86_64 上是 322。musl 的 fexecve()
   就是 execveat(fd, "", argv, envp, AT_EMPTY_PATH)；dropbear 的 session
   子进程靠它 re-exec 自己。内核以前没有这个入口，于是：

     [ERROR] Unknown syscall: 281
     [WARN]  Failed to open '/proc/self/fd/4': 2
     fexecve failed, disabling re-exec: Bad file descriptor

   musl 在 execveat 返回 ENOSYS 后会退到 /proc/self/fd/N，而我们的 procfs
   不提供 fd 链接，所以第二次也失败。这里直接支持两种形式：

     - AT_EMPTY_PATH：从 dirfd 对应的 vfs_file->path 取路径（dropbear 走这条）；
     - 普通 execveat：用 resolve_path_at() 解析 dirfd + 相对/绝对路径。

   解析出的绝对路径直接交给 sys_execve()；它内部还会 resolve 一次，但
   abs_path 以 '/' 开头，等价于原样使用。真正执行仍复用现有的 ELF 加载路径。
*/
void execveat_handler(uint64_t regs[6], trap_frame_t *frame)
{
    int dirfd = (int)regs[0];
    const char *pathname = (const char *)regs[1];
    char **argv = (char **)regs[2];
    char **envp = (char **)regs[3];
    int flags = (int)regs[4];
    char abs_path[512];

    if (flags & ~(AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW)) {
        regs[0] = (uint64_t)(int64_t)-EINVAL;
        return;
    }
    if (!pathname) {
        regs[0] = (uint64_t)(int64_t)-EFAULT;
        return;
    }

    if (flags & AT_EMPTY_PATH) {
        /*
           Linux 要求 pathname 为空串。必须经 copy_from_user_bytes 探测 ——
           用户传个非法指针时，裸读 pathname[0] 会让内核 #PF。
        */
        char first = 0;
        if (copy_from_user_bytes(pathname, &first, 1) < 0) {
            regs[0] = (uint64_t)(int64_t)-EFAULT;
            return;
        }
        if (first != '\0') {
            regs[0] = (uint64_t)(int64_t)-EINVAL;
            return;
        }

        fd_obj_t *obj = task_get_fd(task_current(), dirfd);
        vfs_file_t *vf = fd_obj_file(obj);
        if (!vf) {
            regs[0] = (uint64_t)(int64_t)-EBADF;
            return;
        }
        if (vf->kind != VFS_FILE_EXT4_FILE) {
            /* FAT 上不能执行 ELF；其它类型也不是可执行文件。 */
            regs[0] = (uint64_t)(int64_t)-ENOEXEC;
            return;
        }
        size_t n = strlen(vf->path);
        if (n == 0 || n >= sizeof(abs_path)) {
            regs[0] = (uint64_t)(int64_t)-ENAMETOOLONG;
            return;
        }
        memcpy(abs_path, vf->path, n + 1);
    } else {
        int rc = resolve_path_at(task_current(), dirfd, pathname, abs_path, (int)sizeof(abs_path));
        if (rc < 0) {
            regs[0] = (uint64_t)(int64_t)rc;
            return;
        }
    }

    regs[0] = sys_execve_kernel(abs_path, argv, envp, frame);
}

/* ───────────────────────────────────────────────────────────────
    clone (fork + thread)
   ───────────────────────────────────────────────────────────────
*/
void clone_handler(uint64_t regs[6], task_t *parent, trap_frame_t *frame)
{
    uint64_t flags = regs[0];
    uint64_t child_stack = regs[1];
    uint32_t *parent_tidptr = (uint32_t *)regs[2];
    uint64_t tls = regs[3];
    uint32_t *child_tidptr = (uint32_t *)regs[4];

    /*
       分配子任务槽。走和 task_create 同一条路(task_alloc_slot)——
       以前这里内联抄了一份自己的认领循环, 三个问题：
         1. 无锁：两核同时 fork 会认领到同一个槽(共用 TCB + 栈)；
         2. 不清零 TCB：子进程继承上一个占位者的 cpu_affinity /
            preempt_count 等残值(preempt_count 非 0 = 永久不可抢占)；
         3. 回收循环只判 state == TASK_DEAD, 不判 parent_id：
            A 进程的 fork 会把 B 进程还没 wait 的僵尸收走, B 的
            waitpid 于是拿到 ECHILD(实测 SMP=4 下约 72%)。
       task_alloc_slot 内部已经处理了这三条。
    */
    task_t *child = task_alloc_slot();
    if (!child) {
        KLOG_ERROR("[clone] no free task slots\n");
        regs[0] = (uint64_t)(int64_t)-ENOMEM;
        return;
    }
    if (!task_user_objects_alloc(child)) {
        KLOG_ERROR("[clone] no free files/fs objects\n");
        task_release_objects(child);
        g_slot_occupied[child - g_task_pool] = 0;
        regs[0] = (uint64_t)(int64_t)-ENOMEM;
        return;
    }

    child->id = task_alloc_id();
    child->state = TASK_ALLOCATING;
    child->priority = parent->priority;
    child->domain = TASK_DOMAIN_USER;
    child->sched_policy = parent->sched_policy; /* fork/线程继承调度策略 */
    child->rt_priority = parent->rt_priority;
    child->pi_priority = 0; /* rt_mutex 继承优先级不跨 fork 复制 */
    child->rt_slice = (parent->sched_policy == TASK_SCHED_RR) ? TASK_RR_QUANTUM_TICKS : 0;
    child->is_user_process = true;
    child->user_started = true;
    child->exit_status = 0;
    child->exit_signal = 0;
    child->is_waiting = false;
    child->wait_pid = (uint32_t)-1;
    child->ctid_ptr = 0;
    child->tgid = child->id;
    child->uid = parent->uid;
    child->euid = parent->euid;
    child->gid = parent->gid;
    child->egid = parent->egid;
    child->ctty_pty_idx = parent->ctty_pty_idx;
    child->utime_ns = 0;
    child->stime_ns = 0;
    child->sc_entry_ns = 0;
    child->create_ns = 0;
    bool is_thread_clone = (flags & CLONE_THREAD) != 0;

    if ((flags & CLONE_VM) && !is_thread_clone) {
        KLOG_SYSCALL("[clone/vfork] parent=%u flags=0x%llx: degrade to fork\n", parent->id, flags);
        flags &= ~(CLONE_VM | CLONE_VFORK | CLONE_SETTLS | CLONE_PARENT_SETTID | CLONE_CHILD_CLEARTID);
    }

    /*
       信号处置继承：真正的线程组(CLONE_THREAD + CLONE_VM)共享
       signal_struct，fork/vfork 复制一份。放在分支之前做，失败时
       子任务还没分配页表，回收只需要释放槽位。
    */
    if (is_thread_clone && (flags & CLONE_VM)) {
        child->sig = task_signal_share(parent);
        if (!child->sig) {
            task_release_objects(child);
            g_slot_occupied[child - g_task_pool] = 0;
            regs[0] = (uint64_t)(int64_t)-ENOMEM;
            return;
        }
    } else if (!task_signal_copy(parent, child)) {
        task_release_objects(child);
        g_slot_occupied[child - g_task_pool] = 0;
        regs[0] = (uint64_t)(int64_t)-ENOMEM;
        return;
    }

    if (flags & CLONE_VM) {
        /*
           ── 共享地址空间路径：pthread 才是同一 thread group, vfork 仍是子进程。 ──
           task_alloc_slot 给每个任务分了一份空 mm；线程组改成共享父任务的
           那一份（引用计数 +1），fork 路径则继续用自己那份新 mm。
        */
        mm_put(child->mm);
        child->mm = mm_share(parent->mm);
        child->tgid = parent->tgid ? parent->tgid : parent->id;
        child->user_entry = parent->user_entry;
        child->user_sp = child_stack;
        child->user_stack_top = child_stack;
        child->user_stack_size = parent->user_stack_size;
        child->fs_base = (flags & CLONE_SETTLS) ? tls : parent->fs_base;
        child->parent_id = parent->id;

        if ((flags & CLONE_PARENT_SETTID) && parent_tidptr)
            *parent_tidptr = child->id;
        if ((flags & CLONE_CHILD_CLEARTID) && child_tidptr)
            child->ctid_ptr = (uint64_t)child_tidptr;

        {
            int k = 0;
            while (parent->fs->cwd[k] && k < (int)TASK_CWD_LEN - 1) {
                child->fs->cwd[k] = parent->fs->cwd[k];
                k++;
            }
            child->fs->cwd[k] = '\0';
        }
        if (is_thread_clone) {
            for (uint32_t k = 0; k < TASK_MAX_FD; k++)
                child->files->fd_table[k] = parent->files->fd_table[k];
            memcpy(child->files->fd_cloexec, parent->files->fd_cloexec, sizeof(parent->files->fd_cloexec));
            child->files->fd_console_closed = parent->files->fd_console_closed;
        } else {
            fd_table_inherit(child, parent);
        }
        {
            int k = 0;
            while (parent->name[k] && k < (int)TASK_NAME_LEN - 1) {
                child->name[k] = parent->name[k];
                k++;
            }
            child->name[k] = '\0';
        }

        list_node_init(&child->run_node);
        list_node_init(&child->wait_node);

        child->sp = arch_init_fork_child_stack(child->stack_base, TASK_STACK_SIZE, frame, child_stack,
                                               (flags & CLONE_SETTLS) ? tls : 0);

        KLOG_SYSCALL("[clone/thread] parent=%u child=%u flags=0x%llx tls=0x%llx usp=0x%llx ctid=%p\n", parent->id,
                     child->id, flags, tls, child_stack, child_tidptr);

    } else {
        /* ── fork 路径 ── */
        uint64_t child_pgd_phys = pmm_alloc_pages(&g_pmm, 1);
        if (child_pgd_phys == 0) {
            KLOG_ERROR("[clone] no memory for child pgd\n");
            task_release_objects(child); /* signal/files/fs/mm 都还没发布 */
            g_slot_occupied[child - g_task_pool] = 0;
            regs[0] = (uint64_t)(int64_t)-ENOMEM;
            return;
        }
        void *child_pgd_virt = phys_to_virt(child_pgd_phys);
        void *parent_pgd_virt = phys_to_virt((uint64_t)parent->mm->pgd);
        memset(child_pgd_virt, 0, PAGE_SIZE);

        /* 子进程 PGD 同样需要架构要求的内核映射。 */
        mm_vm_init_user_pgd(child_pgd_virt, child_pgd_phys);

        bool clone_copy_ok = true;

#define CLONE_COPY_RANGE(start, end) \
    do { \
        uint64_t __s = ALIGN_DOWN((start), PAGE_SIZE); \
        uint64_t __e = ALIGN_UP((end), PAGE_SIZE); \
        for (uint64_t va = __s; clone_copy_ok && va < __e; va += PAGE_SIZE) { \
            /* [0,heap_end) 与 [mmap_base,mmap_next) 可能重叠; 已复制的页跳过, 避免重复 map 导致 clone 失败。 */ \
            if (mm_vm_get_paddr(child_pgd_virt, va) != 0) \
                continue; \
            uint64_t src_pa = mm_vm_get_paddr(parent_pgd_virt, va); \
            if (src_pa == 0) \
                continue; \
            bool is_keep = false; \
            CLONE_CHECK_KEEP(parent_pgd_virt, va, is_keep); \
            if (is_keep) { \
                if (mm_vm_map_pages(child_pgd_virt, va, src_pa, 1, VM_PERM_USER) != 0) { \
                    clone_copy_ok = false; \
                    break; \
                } \
                CLONE_MARK_KEEP(child_pgd_virt, va); \
                continue; \
            } \
            bool is_shared = false; \
            CLONE_CHECK_SHARED(parent_pgd_virt, va, is_shared); \
            if (is_shared) { \
                if (mm_vm_map_pages(child_pgd_virt, va, src_pa, 1, VM_PERM_USER) != 0) { \
                    clone_copy_ok = false; \
                    break; \
                } \
                CLONE_MARK_NOFREE(child_pgd_virt, va); \
                if (!shared_page_ref(src_pa)) { \
                    clone_copy_ok = false; \
                    break; \
                } \
                continue; \
            } \
            uint64_t dst_pa = pmm_alloc_pages(&g_pmm, 1); \
            if (dst_pa == 0) { \
                clone_copy_ok = false; \
                break; \
            } \
            memcpy(phys_to_virt(dst_pa), phys_to_virt(src_pa), PAGE_SIZE); \
            if (mm_vm_map_pages(child_pgd_virt, va, dst_pa, 1, VM_PERM_USER) != 0) { \
                pmm_free_pages(&g_pmm, dst_pa, 1); \
                clone_copy_ok = false; \
                break; \
            } \
        } \
    } while (0)

        CLONE_COPY_RANGE(0x0, parent->mm->heap_end);
        /*
           mmap 区从本进程真实的基址扫起, 不是写死的 USER_MMAP_BASE_EXEC。
           PIE 进程的基址是 0x50000000, 用 0x30000000 当起点会逐页空扫
           512MB 的 VA 空洞(实测每次 fork 131,077 次四级页表遍历, 约 9ms)。
           下界取 mmap_base 是安全的：mmap_next 是递增高水位, 且 munmap 的
           回退下限也是 mmap_base(见 mmap.c), 所以 [mmap_base, mmap_next)
           必然覆盖该进程全部的 mmap 映射。
        */
        if (clone_copy_ok && parent->mm->mmap_next > parent->mm->mmap_base)
            CLONE_COPY_RANGE(parent->mm->mmap_base, parent->mm->mmap_next);
        if (clone_copy_ok)
            CLONE_COPY_RANGE(parent->user_stack_top - parent->user_stack_size, parent->user_stack_top);

        /*
           线程里 fork 时，parent->user_stack_top/size 在 clone 时已经被改成
           pthread 栈（见上面 CLONE_VM 分支），上面那条覆盖不到进程主栈；
           而子进程的 argv/envp（environ）仍然指向主栈 —— 缺页就是
           `[exec] EFAULT vec ptr=0x6ffffe58`。这里按固定布局再补一遍主栈，
           已复制的页由 CLONE_COPY_RANGE 的 child-PTE 检查跳过。
        */
        if (clone_copy_ok)
            CLONE_COPY_RANGE(USER_STACK_TOP - USER_STACK_SIZE, USER_STACK_TOP);

        /*
           动态链接器(ld-musl)那一带必须单独复制。

           exec 把 interp 加载在 USER_INTERP_BASE(0x40000000), 而上面三个区间
           一个都不覆盖它([0,heap_end) 只到主程序末端, 对动态 busybox 就是
           0x10E000)。而 musl 的 fork() 正是在 ld-musl 内部调 clone 的 ——
           子进程从 syscall 返回时 PC 就在 0x4003xxxx, 那一页不存在 →
           取指页错误, 子进程一启动就 SIGSEGV。

           实测(SG2002 上跑动态链接的 busybox, 一条 fork 就中)：
             [clone/fork] parent=3 child=4 elr=0x4003d892 usp=0x6ffff690
             [exception] sync: code=12 pc=0x4003d892 stval=0x4003d892
           判据是 code=12(RISC-V 指令页错误)且 stval == pc —— 和 x86_64 那个
           sigret 缺失(RIP==CR2, I/D=1)是同一类指纹：跳到未映射页执行。

           为什么一直没被发现：默认 rootfs 装的是静态 busybox, 没有 interp,
           interp_end 恒为 0, 下面这行是空操作。只有跑动态链接的程序才会撞上。

           为什么不干脆扫 [USER_INTERP_BASE, USER_MMAP_BASE_PIE)：那是 256MB 的
           空洞, 每个 fork 白扫 65536 页 —— 正是 mmap_base 那条注释里抱怨过的
           那种浪费。interp_end 只覆盖真正映射过的部分(ld-musl 约几十页)。
        */
        if (clone_copy_ok && parent->mm->interp_end > USER_INTERP_BASE)
            CLONE_COPY_RANGE(USER_INTERP_BASE, parent->mm->interp_end);

        /*
           线程里 fork 时, 调用者栈是 pthread 栈(通常 mmap 在 mmap 区),
           上面的主栈区间不一定覆盖它; 子进程 execve 时 argv/envp/路径
           都在调用者栈上, 缺页就 EFAULT。以 parent->user_sp 为中心向下
           复制 1 MiB(重复页由 child 已映射检查跳过)。
        */
        if (clone_copy_ok && parent->user_sp > PAGE_SIZE) {
            uint64_t sp = parent->user_sp;
            uint64_t lo = (sp > 256 * PAGE_SIZE) ? sp - 256 * PAGE_SIZE : PAGE_SIZE;
            uint64_t sb = parent->user_stack_top - parent->user_stack_size;
            if (sp < sb || sp >= parent->user_stack_top) {
                KLOG_WARN("[clone] thread fork sp=0x%llx sb=0x%llx st=0x%llx base=0x%llx next=0x%llx "
                          "sp_pte=0x%llx\n",
                          (unsigned long long)sp, (unsigned long long)sb, (unsigned long long)parent->user_stack_top,
                          (unsigned long long)parent->mm->mmap_base, (unsigned long long)parent->mm->mmap_next,
                          (unsigned long long)mm_vm_get_paddr(parent_pgd_virt, sp & ~(PAGE_SIZE - 1)));
            }
            CLONE_COPY_RANGE(lo, sp + PAGE_SIZE);
        }

#if ARCH_X86_64
        /*
           x86_64 的信号返回蹦床页, 必须单独补一页。

           USER_SIGRET_PAGE = 0x70001000, 比用户栈顶 USER_STACK_TOP = 0x70000000
           还高 0x1000 —— 上面三个区间一个都不覆盖它。它由 exec 映射
           (kernel/linux/exec/exec.c 的 4b), fork 却从来没复制过, 于是：

             fork 出来的子进程 → 用户态装了 handler → 收到信号 → handler 返回时
             `ret` 到 sa_restorer = USER_SIGRET_PAGE → 该页不存在 → 取指页故障。

           实测(LTP kill02)：
             User exception #14 at RIP=0x70001000
             User PF CR2=0x70001000, bits: P=0 W=0 U=1 R=0 I=1   ← RIP==CR2 且 I/D=1
           RIP 等于 CR2 且是取指, 正是「跳到未映射页执行」的指纹。

           为什么只有 x86_64 需要：aarch64/riscv64 在 sa_restorer == 0 时是
           在用户栈上写一个 rt_sigreturn 蹦床(见 signal.c), 不依赖固定页。
           x86_64 不能用这招 —— 用户栈是 NX 的, 栈上蹦床取不了指。

           宏内部对未映射页有 `src_pa == 0 → continue` 的保护, 父进程若也没有
           这一页(例如父进程自己就是修复前 fork 出来的), 这里是安全的空操作。
        */
        if (clone_copy_ok)
            CLONE_COPY_RANGE(USER_SIGRET_PAGE, USER_SIGRET_PAGE + PAGE_SIZE);
#endif
#undef CLONE_COPY_RANGE

        if (!clone_copy_ok) {
            KLOG_ERROR("[clone] failed to copy user address space\n");
            task_release_objects(child);
            g_slot_occupied[child - g_task_pool] = 0;
            /*
               不能只 free 根页表：mm_vm_map_pages 已经建好的中间页表,
               已复制的私有页, 已 ref 的共享页(NOFREE)都挂在树上。
               vm_destroy_user_process() 会整棵回收, 并按 KEEP/NOFREE
               的规则处理 leaf。
            */
            vm_destroy_user_process(child_pgd_phys);
            regs[0] = (uint64_t)(int64_t)-ENOMEM;
            return;
        }

        child->mm->pgd = (uint64_t *)child_pgd_phys;
        child->mm->owns_pgd = true;
        child->tgid = child->id;
        child->user_entry = parent->user_entry;
        child->user_sp = child_stack ? child_stack : parent->user_sp;
        child->user_stack_top = parent->user_stack_top;
        child->user_stack_size = parent->user_stack_size;
        child->mm->heap_end = parent->mm->heap_end;
        child->mm->mmap_next = parent->mm->mmap_next;
        child->mm->mmap_base = parent->mm->mmap_base;
        /* 上面已按 [USER_INTERP_BASE, interp_end) 复制过, 子进程同样要记住 */
        child->mm->interp_end = parent->mm->interp_end;
        memcpy(child->mm->exe_path, parent->mm->exe_path, sizeof(child->mm->exe_path));
        child->fs_base = parent->fs_base;
        child->parent_id = parent->id;

        {
            int k = 0;
            while (parent->fs->cwd[k] && k < (int)TASK_CWD_LEN - 1) {
                child->fs->cwd[k] = parent->fs->cwd[k];
                k++;
            }
            child->fs->cwd[k] = '\0';
        }
        /* 深拷贝 fd_table */
        for (uint32_t k = 0; k < TASK_MAX_FD; k++) {
            int pidx = (int)parent->files->fd_table[k];
            if (pidx < 0 || pidx >= FD_POOL_SIZE) {
                child->files->fd_table[k] = -1;
                continue;
            }
            fd_obj_t *src = &g_fd_pool[pidx];
            if (src->type == FDT_FREE) {
                child->files->fd_table[k] = -1;
                continue;
            }
            int new_idx = fd_pool_alloc();
            if (new_idx < 0) {
                KLOG_ERROR("[clone/fork] fd pool full, fd=%u dropped\n", k);
                child->files->fd_table[k] = -1;
                continue;
            }
            g_fd_pool[new_idx] = *src;
            g_fd_pool[new_idx].wq.waiter_count = 0;
            fd_obj_ref(new_idx);
            child->files->fd_table[k] = (int16_t)new_idx;
        }
        memcpy(child->files->fd_cloexec, parent->files->fd_cloexec, sizeof(parent->files->fd_cloexec));
        /* fork 路径不走 fd_table_inherit()，这里要同步 0/1/2 的显式关闭位。 */
        child->files->fd_console_closed = parent->files->fd_console_closed;
        {
            int k = 0;
            while (parent->name[k] && k < (int)TASK_NAME_LEN - 1) {
                child->name[k] = parent->name[k];
                k++;
            }
            child->name[k] = '\0';
        }

        list_node_init(&child->run_node);
        list_node_init(&child->wait_node);

        child->sp = arch_init_fork_child_stack(child->stack_base, TASK_STACK_SIZE, frame, child_stack, 0);

        KLOG_SYSCALL("[clone/fork] parent=%u child=%u elr=0x%llx usp=0x%llx\n", parent->id, child->id,
                     syscall_abi_ip(frame), syscall_abi_user_sp(frame));
    }

    /* 信号继承（signal_struct 已在进入分支前共享/复制） */
    child->pending_sigs = 0;
    child->sig_frame_sp = 0;
    child->sig_saved_blocked = 0;
    child->blocked_sigs = parent->blocked_sigs;
    child->pgid = parent->pgid;
    child->sid = parent->sid;

    /*
       Linux fork 的进程属性继承：
         - umask / 附加组 / rlimits / CPU 亲和性：继承
         - PR_SET_PDEATHSIG：不继承（子进程清零）
         - set_robust_list：不继承
         - nanosleep 状态：清零
    */
    child->umask = parent->umask;
    child->dumpable = parent->dumpable;
    child->no_new_privs = parent->no_new_privs;
    child->personality = parent->personality;
    child->pdeathsig = 0;
    child->robust_list = 0;
    child->sleep_expire_ns = 0;
    child->affinity_mask = parent->affinity_mask;
    child->exec_class = parent->exec_class;
    if (parent->exec_class != 0U) {
        uint32_t class_cpu = sched_pick_class_cpu(parent->exec_class);

        if (class_cpu != CPU_AFFINITY_ANY)
            child->cpu_affinity = class_cpu;
    }
    {
        int32_t ng = parent->ngroups;
        if (ng < 0)
            ng = 0;
        if (ng > (int32_t)TASK_GROUPS_MAX)
            ng = (int32_t)TASK_GROUPS_MAX;
        child->ngroups = ng;
        for (int32_t _g = 0; _g < ng; _g++)
            child->groups[_g] = parent->groups[_g];
    }
    for (uint32_t _r = 0; _r < TASK_RLIMIT_COUNT; _r++) {
        child->rlimit_cur[_r] = parent->rlimit_cur[_r];
        child->rlimit_max[_r] = parent->rlimit_max[_r];
    }

    child->create_ns = kernel_get_ns();
    child->state = TASK_READY;
    sched_enqueue(child);

    /* 父进程返回子进程 PID */
    regs[0] = (uint64_t)child->id;
}

/* ───────────────────────────────────────────────────────────────
    wait4 / waitid
   ───────────────────────────────────────────────────────────────
*/
/*
   wait_write_result - 把 wait 的结果写回用户空间

   ustatus / urusage 是用户给的指针(可为 NULL)。必须走 copy_to_user_bytes：
   以前这里直接 `*wstatus = ...`, 用户传一个非法地址(例如 (void*)-1)就会
   让内核态写到坏地址, 触发 #PF 后落进异常处理的死循环, 整个系统挂死。

   返回 false 表示用户指针非法(调用者应回 -EFAULT)。
*/
static bool wait_write_result(uint64_t ustatus, uint64_t urusage, const task_t *child)
{
    if (ustatus) {
        int status = child->exit_signal ? (int)(child->exit_signal & 0x7F) : (int)((child->exit_status & 0xFF) << 8);
        if (copy_to_user_bytes(&status, (void *)ustatus, sizeof(status)) < 0)
            return false;
    }

    if (urusage) {
        uint64_t ru[18]; /* sizeof(struct rusage) == 144 */
        memset(ru, 0, sizeof(ru));
        ru[0] = child->utime_ns / 1000000000ULL;
        ru[1] = (child->utime_ns % 1000000000ULL) / 1000ULL;
        ru[2] = child->stime_ns / 1000000000ULL;
        ru[3] = (child->stime_ns % 1000000000ULL) / 1000ULL;
        if (copy_to_user_bytes(ru, (void *)urusage, sizeof(ru)) < 0)
            return false;
    }

    return true;
}

void wait_handler(uint64_t regs[6], task_t *me)
{
    int wait_pid = (int)(int32_t)regs[0];
    int options = (int)regs[2];

    const int WNOHANG = 1;

    KLOG_SYSCALL("[wait] enter: pid=%u wait_pid=%d wstatus=0x%llx options=0x%x rusage=0x%llx\n", me->id, wait_pid,
                 regs[1], options, regs[3]);

    /*
       wait4 必须循环：task_block() 并不保证只在目标子进程退出时返回。
       定时器/调度器/信号都可能让它提前醒一次；以前醒后只扫一遍就
       ECHILD，LTP 的 tst_test 因此大面积 BROK（子进程还没退出，父进程
       已经报 waitpid(pid)=ECHILD 并 exit）。
    */
    for (;;) {
        /* 先判断是否存在匹配的子进程 */
        bool has_matching_child = false;
        for (uint32_t i = 0; i < TASK_MAX; i++) {
            if (!g_slot_occupied[i])
                continue;
            task_t *t = &g_task_pool[i];
            if (task_is_thread(t))
                continue;
            if (t->parent_id != me->id)
                continue;
            if (wait_pid > 0 && (int)t->id != wait_pid)
                continue;
            has_matching_child = true;
            break;
        }

        if (!has_matching_child) {
            KLOG_SYSCALL("[wait] pid=%u no matching child for wait_pid=%d\n", me->id, wait_pid);
            regs[0] = (uint64_t)(int64_t)-ECHILD;
            return;
        }

        /* 查找已退出的子进程 */
        task_t *found = NULL;
        for (uint32_t i = 0; i < TASK_MAX; i++) {
            if (!g_slot_occupied[i])
                continue;
            task_t *t = &g_task_pool[i];
            if (task_is_thread(t))
                continue;
            if (t->parent_id != me->id)
                continue;
            if (wait_pid > 0 && (int)t->id != wait_pid)
                continue;
            if (t->state == TASK_DEAD) {
                found = t;
                break;
            }
        }

        if (found) {
            KLOG_SYSCALL("[wait] pid=%u reap child=%u status=%d signal=%d\n", me->id, found->id, found->exit_status,
                         found->exit_signal);
            if (!wait_write_result(regs[1], regs[3], found)) {
                regs[0] = (uint64_t)(int64_t)-EFAULT;
                return;
            }
            regs[0] = (uint64_t)found->id;
            task_reap_dead(found);
            return;
        }

        /* 无已退出的子进程 */
        if (options & WNOHANG) {
            KLOG_SYSCALL("[wait] pid=%u WNOHANG no exited child\n", me->id);
            regs[0] = 0;
            return;
        }

        KLOG_SYSCALL("[wait] pid=%u block wait_pid=%d\n", me->id, wait_pid);
        me->is_waiting = true;
        me->wait_pid = (wait_pid > 0) ? (uint32_t)wait_pid : (uint32_t)-1;
        task_block(NULL);
        me->is_waiting = false;

        /*
           这里不直接返回 -EINTR：LTP 的 heartbeat 用 SIGUSR1，signal()
           在 Linux 上是 SA_RESTART 语义，wait4 应当继续睡。终止类信号
           由调度/退出路径处理；这里只处理“醒来后重新检查孩子”。
        */
    }
}
