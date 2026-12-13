/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   syscall_internal.h - 内核 syscall 实现内部共享头

   仅供 kernel/linux 目录下的 C 文件使用。包含：
     - Linux/x86 syscall 号常量
     - ioctl request 码
     - POSIX errno 值
     - 与 musl/glibc 用户空间对齐的 kernel-side struct
     - CLONE/FUTEX/MAP/SIG_* 标志

   不要在驱动或用户接口中包含。
*/
#ifndef KERNEL_SYSCALL_INTERNAL_H
#define KERNEL_SYSCALL_INTERNAL_H

#include "types.h"
#include "arch.h"

/* 前向声明(避免拉入 task/task.h 的整套依赖) */
struct task;
typedef struct task task_t;

/* ── Linux AArch64 / RISC-V 标准系统调用号 ──────────────────────── */
#define LINUX_SYS_GETCWD     17
#define LINUX_SYS_DUP        23
#define LINUX_SYS_DUP3       24
#define LINUX_SYS_FCNTL      25
#define LINUX_SYS_IOCTL      29
#define LINUX_SYS_MKNODAT    33
#define LINUX_SYS_MKDIRAT    34
#define LINUX_SYS_UNLINKAT   35
#define LINUX_SYS_LINKAT     37
#define LINUX_SYS_RENAMEAT   38
#define LINUX_SYS_FTRUNCATE  46
#define LINUX_SYS_FACCESSAT  48
#define LINUX_SYS_CHDIR      49
#define LINUX_SYS_MKNOD      133 /* x86_64 raw */
#define LINUX_SYS_OPENAT     56
#define LINUX_SYS_CLOSE      57
#define LINUX_SYS_PIPE2      59
#define LINUX_SYS_GETDENTS64 61
#define LINUX_SYS_LSEEK      62
#define LINUX_SYS_READ       63
#define LINUX_SYS_WRITE      64
#define LINUX_SYS_READV      65
#define LINUX_SYS_WRITEV     66
#define LINUX_SYS_PREAD64    67
#define LINUX_SYS_PWRITE64   68
#define LINUX_SYS_SENDFILE   71 /* AArch64/RISC-V sendfile64 */
#define LINUX_SYS_PSELECT6   72
#define LINUX_SYS_PPOLL      73
#define LINUX_SYS_READLINKAT 78
#define LINUX_SYS_NEWFSTATAT 79
#define LINUX_SYS_FSTAT      80
#define LINUX_SYS_FSYNC      82
#define LINUX_SYS_FDATASYNC  83
#define LINUX_SYS_EXIT       93
#define LINUX_SYS_EXIT_GROUP 94
/* reboot(2)：aarch64 / riscv64 = 142（x86_64 是 169，走翻译表） */
#define LINUX_SYS_REBOOT          142
#define LINUX_SYS_WAITID          95
#define LINUX_SYS_SET_TID_ADDR    96
#define LINUX_SYS_FUTEX           98
#define LINUX_SYS_SET_ROBUST_LIST 99
#define LINUX_SYS_GET_ROBUST_LIST 100
#define LINUX_SYS_NANOSLEEP       101
#define LINUX_SYS_CLOCK_NANOSLEEP 115
#define LINUX_SYS_CLOCK_GETTIME   113
#define LINUX_SYS_GETCPU          168
#define LINUX_SYS_SCHED_YIELD     124
#define LINUX_SYS_KILL            129
#define LINUX_SYS_TKILL           130
#define LINUX_SYS_TGKILL          131
#define LINUX_SYS_RT_SIGACTION    134
#define LINUX_SYS_RT_SIGPROCMASK  135
#define LINUX_SYS_RT_SIGPENDING   136
#define LINUX_SYS_RT_SIGRETURN    139
#define LINUX_SYS_SETGID          144
#define LINUX_SYS_SETUID          146
#define LINUX_SYS_SETRESUID       147
#define LINUX_SYS_GETRESUID       148
#define LINUX_SYS_SETRESGID       149
#define LINUX_SYS_GETRESGID       150
#define LINUX_SYS_SETPGID         154
#define LINUX_SYS_GETPGID         155
#define LINUX_SYS_GETSID          156
#define LINUX_SYS_SETSID          157
#define LINUX_SYS_GETGROUPS       158
#define LINUX_SYS_SETGROUPS       159

/* times(2)：x86_64 是 100，aarch64/riscv64 是 153；内部统一用 153。
   x86_translate_syscall() 负责把 100 映射过来。 */
#define LINUX_SYS_TIMES 153

/* personality(2)：x86_64 是 135，aarch64/riscv64 是 92。 */
#define LINUX_SYS_PERSONALITY 92
#define LINUX_SYS_UNAME       160
#define LINUX_SYS_GETRLIMIT   163
#define LINUX_SYS_SETRLIMIT   164
#define LINUX_SYS_GETRUSAGE   165
#define LINUX_SYS_UMASK       166
#define LINUX_SYS_PRCTL       167
#define LINUX_SYS_GETPID      172
#define LINUX_SYS_GETPPID     173
#define LINUX_SYS_GETUID      174
#define LINUX_SYS_GETEUID     175
#define LINUX_SYS_GETGID      176
#define LINUX_SYS_GETEGID     177
#define LINUX_SYS_GETTID      178
#define LINUX_SYS_SYSINFO     179
#define LINUX_SYS_SOCKET      198
#define LINUX_SYS_SOCKETPAIR  199
#define LINUX_SYS_BIND        200
#define LINUX_SYS_LISTEN      201
#define LINUX_SYS_ACCEPT      202
#define LINUX_SYS_CONNECT     203
#define LINUX_SYS_GETSOCKNAME 204
#define LINUX_SYS_GETPEERNAME 205
#define LINUX_SYS_SENDTO      206
#define LINUX_SYS_RECVFROM    207
#define LINUX_SYS_SETSOCKOPT  208
#define LINUX_SYS_GETSOCKOPT  209
#define LINUX_SYS_SHUTDOWN    210
#define LINUX_SYS_SENDMSG     211
#define LINUX_SYS_RECVMSG     212
#define LINUX_SYS_ACCEPT4     242
#define LINUX_SYS_BRK         214
#define LINUX_SYS_MUNMAP      215
#define LINUX_SYS_MREMAP      216
#define LINUX_SYS_SIGALTSTACK 132
#define LINUX_SYS_CLONE       220
#define LINUX_SYS_EXECVE      221
#define LINUX_SYS_EXECVEAT    281
#define LINUX_SYS_MMAP        222
#define LINUX_SYS_MPROTECT    226
#define LINUX_SYS_MADVISE     233
#define LINUX_SYS_WAIT4       260
#define LINUX_SYS_PRLIMIT64   261
#define LINUX_SYS_RENAMEAT2   276
#define LINUX_SYS_GETRANDOM   278
#define LINUX_SYS_FACCESSAT2  439

/* ── epoll (AArch64 / RISC-V 号) ─────────────────────────────────── */
#define LINUX_SYS_EPOLL_CREATE1 20
#define LINUX_SYS_EPOLL_CTL     21
#define LINUX_SYS_EPOLL_PWAIT   22

/*
   eventfd2 (AArch64 / RISC-V 号，asm-generic 只定义了 19)。
   旧号 eventfd 只在 x86_64 上存在（284），由 x86_translate_syscall()
   翻译成 eventfd2；asm-generic 的 434 是 pidfd_open，不能拿来复用。
*/
#define LINUX_SYS_EVENTFD2 19

/* eventfd2 flags（值与 Linux uapi 一致） */
#define EFD_SEMAPHORE 0x00001
#define EFD_NONBLOCK  0x00800
#define EFD_CLOEXEC   0x80000

/* x86_64 专属或翻译后的伪号(使用顶部空段避免与 Linux 号冲突) */
#define X86_SYS_ARCH_PRCTL 0x7FFFFFFDULL
#define X86_SYS_RSEQ       0x7FFFFFFCULL
#define X86_SYS_POLL       0x7FFFFFFBULL
#define X86_SYS_SELECT     0x7FFFFFFAULL

/*
   x86_translate_syscall() 打的桩标记：主 switch 不处理，syscall_handler
   看到后直接返回。

   ⚠️ 这里的每个值都必须唯一，并且**不要**和上面的 X86_SYS_* 撞车 ——
   第一次给 ENOSYS 桩选 0x7FFFFFFD 时正好撞上 X86_SYS_ARCH_PRCTL，
   结果 musl 用 arch_prctl 建 TLS 时被当成"不支持的 syscall"，busybox
   直接卡死在启动阶段（症状是 loader 打完 "Loading /busybox" 就没下文）。
*/
#define SYSCALL_STUB_OK      0x7FFFFFFEULL /* 兼容桩：无副作用，返回 0 */
#define SYSCALL_STUB_ENOSYS  0x7FFFFFF9ULL /* 明确不支持：返回 -ENOSYS */
#define SYSCALL_STUB_UNKNOWN 0x7FFFFFF8ULL /* x86 没翻译过的号：报 Unknown + ENOSYS */

/* x86_64 有独立的 chmod/fchmod/chown/fchown（aarch64/riscv 没有这四个，
   只有 fchmodat/fchownat/fchmod/fchown），翻译成内部伪号统一处理。 */
#define LINUX_SYS_CHMOD  0x7FFFFF01ULL
#define LINUX_SYS_FCHMOD 0x7FFFFF02ULL
#define LINUX_SYS_CHOWN  0x7FFFFF03ULL
#define LINUX_SYS_FCHOWN 0x7FFFFF04ULL

/* ── CLONE flags (来自 Linux <sched.h>) ──────────────────────────── */
#define CLONE_VM             0x00000100UL
#define CLONE_FS             0x00000200UL
#define CLONE_FILES          0x00000400UL
#define CLONE_SIGHAND        0x00000800UL
#define CLONE_VFORK          0x00004000UL
#define CLONE_THREAD         0x00010000UL
#define CLONE_SETTLS         0x00080000UL
#define CLONE_PARENT_SETTID  0x00100000UL
#define CLONE_CHILD_CLEARTID 0x00200000UL

/* ── futex 操作码 ────────────────────────────────────────────────── */
#define FUTEX_WAIT           0
#define FUTEX_WAKE           1
#define FUTEX_PRIVATE_FLAG   128
#define FUTEX_CLOCK_REALTIME 256

/* ── sigprocmask how 值 ──────────────────────────────────────────── */
#define SIG_BLOCK   0
#define SIG_UNBLOCK 1
#define SIG_SETMASK 2

/* ── ioctl request codes ─────────────────────────────────────────── */
#define TCGETS     0x5401
#define TCSETS     0x5402
#define TCSETSW    0x5403
#define TCSETSF    0x5404
#define TIOCGWINSZ 0x5413
#define TIOCSWINSZ 0x5414
#define TIOCGPGRP  0x540f
#define TIOCSPGRP  0x5410
#define TIOCSCTTY  0x540e
#define TIOCNOTTY  0x5422
#define FIONBIO    0x5421
#define FIONREAD   0x541b
#define TIOCGPTN   0x80045430
#define TIOCSPTLCK 0x40045431

/* ── mmap 标志 ───────────────────────────────────────────────────── */
#define MAP_SHARED    0x01
#define MAP_ANONYMOUS 0x20
#define MAP_PRIVATE   0x02
#define MAP_FIXED     0x10
#define MMAP_FAILED   ((uint64_t)(int64_t)-1)

/* ── POSIX errno 值 ──────────────────────────────────────────────── */
#define EPERM         1
#define ENOSYS        38
#define ESRCH         3
#define EBADF         9
#define EIO           5
#define ENXIO         6
#define ENODEV        19
#define E2BIG         7
#define ENOEXEC       8
#define EINVAL        22
#define ENOENT        2
#define ENOMEM        12
#define EAGAIN        11
#define EBUSY         16
#define EINTR         4
#define EFAULT        14
#define ERANGE        34
#define ECHILD        10
#define ENOTDIR       20
#define EISDIR        21
#define ENAMETOOLONG  36
#define ENFILE        23
#define EMFILE        24
#define ENOTTY        25
#define ESPIPE        29
#define ENOTSUP       95
#define EAFNOSUPPORT  97
#define EADDRINUSE    98
#define EADDRNOTAVAIL 99
#define ENETUNREACH   101
#define ECONNABORTED  103
#define ECONNRESET    104
#define ENOBUFS       105
#define EISCONN       106
#define ENOTCONN      107
#define ETIMEDOUT     110
#define ECONNREFUSED  111
#define EINPROGRESS   115
#define EALREADY      114
#define EPIPE         32

/* ── *at 系列标志 ────────────────────────────────────────────────── */
#define AT_FDCWD            -100
#define AT_REMOVEDIR        0x200
#define AT_SYMLINK_NOFOLLOW 0x100
#define AT_EMPTY_PATH       0x1000

/* ── x86_64 MSR / arch_prctl 常量 ────────────────────────────────── */
#if ARCH_X86_64
#define X86_MSR_IA32_FS_BASE 0xC0000100U
#define X86_ARCH_SET_FS      0x1002UL
#define X86_ARCH_GET_FS      0x1003UL
#endif

/* ── Linux termios (TCGETS/TCSETS) 最小 ABI 视图 ─────────────────── */
struct kernel_termios {
    uint32_t c_iflag;
    uint32_t c_oflag;
    uint32_t c_cflag;
    uint32_t c_lflag;
    uint8_t c_line;
    uint8_t c_cc[19];
};

/* ── 内核侧 sigaction 布局(与 musl/glibc 用户空间对齐)─────────── */
struct kernel_sigaction {
    uint64_t sa_handler;   /* SIG_DFL(0) / SIG_IGN(1) / 用户 handler 地址 */
    uint64_t sa_flags;     /* SA_RESTORER 等标志 */
    uint64_t sa_restorer;  /* rt_sigreturn 蹦床(SA_RESTORER 置位时有效) */
    uint64_t sa_mask;      /* handler 执行期间额外屏蔽的信号位图 (8 bytes) */
    uint8_t _pad[128 - 8]; /* musl sigset_t 占 128 bytes, 内核只用前 8 */
};

/* ── TIOCGWINSZ 输出 ─────────────────────────────────────────────── */
struct kernel_winsize {
    uint16_t ws_row;
    uint16_t ws_col;
    uint16_t ws_xpixel;
    uint16_t ws_ypixel;
};

/* ── poll / ppoll 用 ─────────────────────────────────────────────── */
struct kernel_pollfd {
    int fd;
    short events;
    short revents;
};

/* ── uname 输出 ──────────────────────────────────────────────────── */
struct kernel_utsname {
    char sysname[65];
    char nodename[65];
    char release[65];
    char version[65];
    char machine[65];
    char domainname[65];
};

/* ── writev 用 ───────────────────────────────────────────────────── */
struct kernel_iovec {
    uint64_t iov_base;
    uint64_t iov_len;
};

/* ── sendmsg / recvmsg 用（Linux 64 位布局，三架构一致）────────────── */
struct kernel_msghdr {
    uint64_t msg_name;
    uint32_t msg_namelen;
    uint32_t __pad0;
    uint64_t msg_iov;
    uint64_t msg_iovlen;
    uint64_t msg_control;
    uint64_t msg_controllen;
    int32_t msg_flags;
    uint32_t __pad1;
};

/* ── clock_gettime / nanosleep 用 ────────────────────────────────── */
struct kernel_timespec {
    int64_t tv_sec;
    int64_t tv_nsec;
};

/* ── getrlimit / setrlimit / prlimit64 用 ────────────────────────── */
struct kernel_rlimit {
    uint64_t rlim_cur;
    uint64_t rlim_max;
};

/* ── sysinfo 输出(Linux 64-bit ABI)──────────────────────────────── */
struct kernel_sysinfo {
    int64_t uptime;
    uint64_t loads[3];
    uint64_t totalram;
    uint64_t freeram;
    uint64_t sharedram;
    uint64_t bufferram;
    uint64_t totalswap;
    uint64_t freeswap;
    uint16_t procs;
    uint16_t pad;
    uint64_t totalhigh;
    uint64_t freehigh;
    uint32_t mem_unit;
};

/* ═══════════════════════════════════════════════════════════════════
   内部共享 helper：跨多个 syscall 子模块使用
   ═══════════════════════════════════════════════════════════════════
*/

/* ── 硬件单调时钟(arch 无关接口)─────────────────────────────── */
#include "driver/time.h"

static inline uint64_t kernel_get_ns(void)
{
    return timer_get_ns();
}

/* 墙上时钟（秒）：RTC/superblock 基准 + 单调时钟。utimensat 用。 */
uint64_t sys_realtime_sec(void);

/* ── 由 fs/tty.c 提供, 跨模块可见 ─────────────────────────────── */
void signal_check_uart(void);
int uart_ringbuf_empty(void);

/* syscall 入口次数计数(早期调试日志使用) */
extern volatile uint32_t g_syscall_entry_count;

#if ARCH_X86_64
/* 由 mm/pmap_compat.c 提供, 由 task switch / arch_prctl 调用 */
void x86_write_fs_base(uint64_t fs_base);
#endif

/* ── syscall case 处理器：在 syscall.c 的 switch 中以一行调用形式分派
      每个 handler 将结果写回 regs[0]
   ───────────────────────────────────────────────────────────────
*/
void poll_handler(uint64_t regs[6], uint64_t syscall_num, task_t *current);
void select_handler(uint64_t regs[6], uint64_t syscall_num, task_t *current);
void epoll_create1_handler(uint64_t regs[6], task_t *current);
void epoll_ctl_handler(uint64_t regs[6], task_t *current);
void epoll_pwait_handler(uint64_t regs[6], task_t *current);
void eventfd2_handler(uint64_t regs[6], task_t *current);
void getrandom_handler(uint64_t regs[6]);
#if ARCH_X86_64
void arch_prctl_handler(uint64_t regs[6], task_t *current);
#endif

/* ── 信号子系统(kernel/linux/core/signal.c)─────────────────────── */
/* trap_frame_t 在各架构 include/arch/<arch>/exception.h 中定义为匿名 struct
   的 typedef, 无法前向声明, 因此这里直接 include。
*/
#include "exception.h"

void deliver_pending_signals(task_t *t, trap_frame_t *frame);
void signal_deliver_from_trap(void *frame_ptr);
void sigaction_handler(uint64_t regs[6], task_t *current);
void sigprocmask_handler(uint64_t regs[6], task_t *current);
void sigaltstack_handler(uint64_t regs[6], task_t *current);
void sigpending_handler(uint64_t regs[6], task_t *current);
void sigreturn_handler(uint64_t regs[6], task_t *current, trap_frame_t *frame);
void kill_handler(uint64_t regs[6], task_t *current);
void tkill_handler(uint64_t regs[6]);
void tgkill_handler(uint64_t regs[6]);

/* ── core/ 子系统：进程/线程/调度 ─────────────────────────────── */
/* 进程生命周期(core/proc_lifecycle.c) */
void exit_handler(uint64_t regs[6]) __attribute__((noreturn));
void exit_group_handler(uint64_t regs[6]) __attribute__((noreturn));
void clone_handler(uint64_t regs[6], task_t *parent, trap_frame_t *frame);
void execve_handler(uint64_t regs[6], trap_frame_t *frame);
void execveat_handler(uint64_t regs[6], trap_frame_t *frame);
void wait_handler(uint64_t regs[6], task_t *me);

/* 进程身份/进程组/会话(core/proc_ids.c) */
void proc_ids_handler(uint64_t syscall_num, uint64_t regs[6], task_t *current);

/* 调度(core/sched.c) */
void sched_yield_handler(uint64_t regs[6]);
void nanosleep_handler(uint64_t regs[6]);
void clock_nanosleep_handler(uint64_t regs[6]);

/* futex 派发(core/futex.c) */
void futex_handler(uint64_t regs[6]);

/* ── 路径/字符串辅助(fs/path.c, 核心模块共享) ────────────────── */
void resolve_path(const char *cwd, const char *path, char *out, int outlen);
int copy_string_from_user(const char *ustr, char *kbuf, int maxlen);
int copy_string_to_user(const char *kstr, char *ubuf, int maxlen);
int copy_from_user_bytes(const void *usrc, void *kdst, uint64_t len);
int copy_to_user_bytes(const void *ksrc, void *udst, uint64_t len);

/*
   用户地址是否"范围合法且每一页都映射着"。copy_*_user_bytes 内部就是用它。
   需要自己校验用户指针时(例如 copy_iov_from_user)也应当用这个, 而不是
   只查范围的 user_range_ok —— 只查范围挡不住"合法但已 munmap"的地址,
   那种地址会让后续裸拷贝变成内核态 #PF。见 fs/path.c 里的详细说明。
*/
bool user_range_accessible(const void *ptr, uint64_t len);

/* ── fs/ 子系统：文件 / 目录 / TTY ─────────────────────────────── */
/* 文件 I/O(fs/file_io.c) */
void read_handler(uint64_t regs[6], task_t *current);
void readv_handler(uint64_t regs[6], task_t *current);
void pread64_handler(uint64_t regs[6], task_t *current);
void write_handler(uint64_t regs[6], task_t *current);
void writev_handler(uint64_t regs[6], task_t *current);
void pwrite64_handler(uint64_t regs[6], task_t *current);
void lseek_handler(uint64_t regs[6], task_t *current);
void sendfile_handler(uint64_t regs[6], task_t *current);

/* 身份/资源/时间类(core/resource.c) */
void syscall_groups_handler(uint64_t syscall_num, uint64_t regs[6], task_t *task);
void syscall_rlimit_handler(uint64_t syscall_num, uint64_t regs[6], task_t *task);
void syscall_umask_handler(uint64_t regs[6], task_t *task);
void syscall_prctl_handler(uint64_t regs[6], task_t *task);
void syscall_robust_list_handler(uint64_t regs[6], task_t *task);
void syscall_get_robust_list_handler(uint64_t regs[6], task_t *task);
void syscall_times_handler(uint64_t regs[6], task_t *task);
void syscall_personality_handler(uint64_t regs[6], task_t *task);

/* 文件操作(fs/file_ops.c) */
void openat_handler(uint64_t regs[6], task_t *current);
void mknod_handler(uint64_t regs[6], task_t *current, bool at);
void chmod_handler(uint64_t regs[6], task_t *current, bool at);
void chown_handler(uint64_t regs[6], task_t *current, bool at);
void fchmod_handler(uint64_t regs[6], task_t *current);
void fchown_handler(uint64_t regs[6], task_t *current);
void utimensat_handler(uint64_t regs[6], task_t *current);
void mount_handler(uint64_t regs[6], task_t *current);
void umount2_handler(uint64_t regs[6], task_t *current);
void close_handler(uint64_t regs[6], task_t *current);
void dup_handler(uint64_t regs[6], task_t *current);
void dup3_handler(uint64_t regs[6], task_t *current);
void fcntl_handler(uint64_t regs[6], task_t *current);
void pipe2_handler(uint64_t regs[6], task_t *current);

/* stat / 目录读取(fs/file_stat.c) */
void fstat_handler(uint64_t regs[6], task_t *current);
void newfstatat_handler(uint64_t regs[6], task_t *current);
void readlinkat_handler(uint64_t regs[6], task_t *current);
void faccessat_handler(uint64_t regs[6], task_t *current);
void getdents64_handler(uint64_t regs[6], task_t *current);

/* 目录与命名(fs/dir.c) */
void getcwd_handler(uint64_t regs[6], task_t *current);
void chdir_handler(uint64_t regs[6], task_t *current);
void renameat_handler(uint64_t regs[6], task_t *current);
void renameat2_handler(uint64_t regs[6], task_t *current);
void unlinkat_handler(uint64_t regs[6], task_t *current);

/* ioctl(fs/ioctl.c) */
void ioctl_handler(uint64_t regs[6], task_t *current);

/* 网络 socket(net/sock_syscall.c) */
void socket_handler(uint64_t regs[6], task_t *current);
void socketpair_handler(uint64_t regs[6], task_t *current);
void bind_handler(uint64_t regs[6], task_t *current);
void listen_handler(uint64_t regs[6], task_t *current);
void accept_handler(uint64_t regs[6], task_t *current);
void connect_handler(uint64_t regs[6], task_t *current);
void sendto_handler(uint64_t regs[6], task_t *current);
void recvfrom_handler(uint64_t regs[6], task_t *current);
void sendmsg_handler(uint64_t regs[6], task_t *current);
void recvmsg_handler(uint64_t regs[6], task_t *current);
void setsockopt_handler(uint64_t regs[6], task_t *current);
void getsockopt_handler(uint64_t regs[6], task_t *current);
void getpeername_handler(uint64_t regs[6], task_t *current);
void getsockname_handler(uint64_t regs[6], task_t *current);
void shutdown_handler(uint64_t regs[6], task_t *current);

/*
   ── TASK_TEST=1 专用测试 syscall(仅 TASK_INFRA_TEST 编译)────────

   内核没有「用户态 completion」这种正式接口；为了从用户态直接压
   completion_wait()/completion_complete_all(), 在测试变体里加三个
   伪号。它们不在 Linux 号空间里, 也不经过 x86 号翻译(> 1000)。

   用户态程序 apps/c/task_completion_test.c 里手抄同样的值。

   注意： 这段放在文件末尾, 与上面的标准号块用空行隔开：clang-format 的
      AlignConsecutiveMacros 会把连续的宏按最长名字对齐, 把 0x7FFF...
      插进标准号块会重排上百行。
*/
#define AVATAR_SYS_COMPLETION_WAIT     0x7FFF1000ULL
#define AVATAR_SYS_COMPLETION_COMPLETE 0x7FFF1001ULL
#define AVATAR_SYS_COMPLETION_RESET    0x7FFF1002ULL

#endif /* KERNEL_SYSCALL_INTERNAL_H */
