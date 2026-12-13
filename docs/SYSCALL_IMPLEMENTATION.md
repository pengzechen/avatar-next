# 系统调用实现现状

**统计日期**: 2026-12-05
**统计口径**: `kernel/linux/syscall.c` 主 `switch` 里的 108 个具名
`LINUX_SYS_*` 入口。裸号兼容项（statfs / setitimer / affinity 等）和历史的
`SYS_*` 自定义 ABI 单独统计，不与这 108 个混在一起。

> **“完整”是相对本项目定位而言**：核心路径可用、常见参数和错误路径基本正确、
> 有 LTP 或 busybox 实际使用验证；**不等于**与 Linux 逐条语义一致。
> 例如几乎所有实现都不支持全部 flag、权限模型、siginfo、审计/namespace 等。

## 一、结论

| 状态 | 数量 | 占比 |
|------|------|------|
| ✅ 相对完整 | **39** | 36% |
| ⚠️ 不完整（能用，但缺选项/边界/错误语义） | **69** | 63% |
| ❌ 桩（ENOSYS 或静默返回成功） | **2** | 2% |
| **合计** | **110** | 100% |

2026-12 又补了 `mremap`（216 / x86 25）和 `sigaltstack`（132 / x86 131），
并给 aarch64/riscv 的 xattr 号段 5..14 加了 `ENOTSUP`（让 `shutil.copystat`
忽略，`ENOSYS` 会让 setuptools 的 copytree 失败）。

2026-12 补上了 `eventfd2`（含 `EFD_SEMAPHORE`/`EFD_NONBLOCK`/`EFD_CLOEXEC`）
和 AF_UNIX `socketpair`（`SOCK_STREAM`/`SOCK_DGRAM`，read/write、
sendmsg/recvmsg、poll/epoll、shutdown 都可用），nginx/uWSGI 的相关
`ENOSYS` 已消失。剩余 2 个桩：`waitid` 明确返回 `ENOSYS`，`madvise`
仍是**静默成功型桩**，调用方会以为操作生效了。`sendmsg/recvmsg` 已在
2026-12 补上（iovec 聚合/散开 + 用户指针拷贝），musl 的 DNS 解析因此可用。2026-11 的第四轮已经把原先 10 个静默桩（`mprotect`、
`nanosleep`、`getrlimit`/`setrlimit`/`prlimit64`、`umask`、`prctl`、
`set_robust_list`、`getgroups`/`setgroups`）改成真实实现。

## 二、按子系统拆分

| 子系统 | 总数 | 完整 | 不完整 | 桩 |
|--------|------|------|--------|----|
| 进程 / 身份 | 31 | 18 | 12 | 1 |
| 文件 / I/O | 30 | 6 | 24 | 0 |
| 内存 | 5 | 1 | 3 | 1 |
| 信号 / 事件 | 10 | 5 | 5 | 0 |
| 系统信息 / 时间 | 16 | 9 | 7 | 0 |
| 网络 | 16 | 0 | 16 | 0 |

文件 I/O 没有桩，但 24/30 不完整：主路径都能用，缺的是错误语义和边界
（目录读写、重复 close、`O_CLOEXEC`、dirfd 校验等）。网络同理：
AF_INET TCP/UDP 基本可用，但没有一条达到“完整”。

## 二点五、翻译层的"静默桩"（2026-12 修正）

x86_64 的 syscall 号要经 `x86_translate_syscall()` 翻到主 switch 使用的
AArch64/RISC-V 号。这里原来有两类问题，都修掉了：

1. **静默返回 0 的元数据桩**：`chmod/fchmod/chown/fchown/fchownat/fchmodat`
   映射到"返回 0"，`symlink`/`utimensat` 落到同一个桩。结果 busybox 的
   `touch` 新文件不创建、`chmod` 不改权限、`ln -s` 不建链接，全部报成功 ——
   比报错更坑。现在：
   - `chmod`/`chown` **真正实现**（VFS → lwext4 `ext4_mode_set`/`ext4_owner_set`，
     已加 `--wrap` 全局 fs 锁）；devpts 节点（`/dev/pts/*`、`/dev/ptmx`）
     的 mode/owner 固定，直接返回 0（dropbear 每个会话都要 chown/chmod 它）；
   - `utimensat` **真正实现**（2026-12）：写回 ext4 inode 的
     atime/mtime/ctime（`ext4_time_set`），支持 `times == NULL`、
     `UTIME_NOW`、`UTIME_OMIT` 和 `futimens(fd, ...)`；FAT/pseudofs 返回
     `ENOSYS`，devpts 节点返回 0。之前返回 ENOSYS 会让 setuptools 的
     `egg_info` 挂掉（`pip install uwsgi` 的 "Cannot update time stamp of
     directory 'uWSGI.egg-info'"）；
   - `symlink` 仍明确返回 `ENOSYS`；
   - `msync` 保留"返回 0"（无副作用的兼容桩）；`sigaltstack` 已实现。
2. **未翻译的 x86 号落进了主 switch**：主 switch 的 case 用的是 AArch64/RISC-V
   号，两个号段大量重叠，例如 x86 `futimesat`=261 撞上内部 `prlimit64`=261
   （musl 的 utimensat 回退拿到 ESRCH），x86 `sched_getaffinity`=204 撞上
   `getsockname`=204（`nproc` 报 EBADF）。现在翻译表的 default 打
   `SYSCALL_STUB_UNKNOWN`：记一条 `Unknown syscall` + 返回 ENOSYS；
   主 switch 里按 x86 原始号实现的几条（statfs/fstatfs/sync/linkat/membarrier）
   在翻译表里显式放行。

## 三、明细

### ✅ 相对完整（39）

- **进程 / 身份**：`exit`, `execve`, `wait4`, `gettid`, `getpid`, `getppid`,
  `getuid`, `geteuid`, `getgid`, `getegid`, `getresuid`, `getresgid`,
  `getpgid`, `getsid`, `setsid`, `sched_yield`, `getgroups`, `setgroups`
- **文件 / I/O**：`pread64`, `pwrite64`, `lseek`, `dup`, `fstat`, `getcwd`
- **内存**：`brk`
- **信号 / 事件**：`rt_sigprocmask`, `rt_sigpending`, `rt_sigreturn`,
  `epoll_create1`, `eventfd2`（阻塞/非阻塞、EFD_SEMAPHORE、poll/epoll 均已验证）
- **系统信息 / 时间**：`getcpu`, `getrlimit`, `setrlimit`, `prlimit64`,
  `umask`, `set_robust_list`, `nanosleep`, `times`, `personality`

### ⚠️ 不完整（67）

**进程 / 身份（11）**

| syscall | 主要缺口 |
|---|---|
| `clone` | fork 和 pthread 线程可用；vfork 退化成 fork，未实现的 flag 被忽略 |
| `exit_group` | 通过 `sched_kill_task()` 在目标核 `rq_lock` 下置 DEAD 并摘链；不等待兄弟线程真正下 CPU 就返回 |
| `set_tid_addr` | 清 CTID 时裸写用户指针，坏地址可导致内核 #PF |
| `get_robust_list` | 返回 `task_t.robust_list`，让 musl 认为 robust mutex 可用；还没有 owner-died 链表遍历，`get_robust_list(pid!=self)` 只看当前任务 |
| `setuid` / `setgid` / `setresuid` / `setresgid` | 直接改 ID；无权限检查、无 saved-set 语义 |
| `setpgid` | 不校验 pgid 是否存在/同会话（`setpgid02` 失败） |
| `kill` / `tkill` / `tgkill` | 无权限检查；`kill(-1)` 只广播当前 pgid；信号队列满不返回 EAGAIN（`tgkill02` 失败） |

**文件 / I/O（24）**

| syscall | 主要缺口 |
|---|---|
| `openat` | dirfd 非目录已改返 `ENOTDIR`（`openat01` 通过）；`O_NOFOLLOW`/`O_SYNC`/`O_TMPFILE` 等未实现 |
| `close` | 重复 close 返回 `EBADF`（`close02` 通过）；fd 0/1/2 可显式 close，之后 open/dup 会按最小 fd 复用（busybox ash 后台任务依赖这一点） |
| `read` / `write` / `readv` / `writev` | 参数校验和部分写/目录语义不全（`read02`/`write03` 失败） |
| `ftruncate` | ext4 只支持缩小，扩大是空操作；FAT 才补零扩展 |
| `fsync` / `fdatasync` | ext4 上是空操作；FAT 真正 `f_sync` |
| `dup3` | flags 只接受 `O_CLOEXEC`，其余 `EINVAL`；同 fd 返回 `EINVAL`（`dup3_02` 通过） |
| `fcntl` | 只支持 `F_GETFD/F_SETFD/F_GETFL/F_SETFL/F_DUPFD/F_DUPFD_CLOEXEC`；锁相关命令走 default 且返回 0 |
| `pipe2` | `O_NONBLOCK` 生效并反映到 `F_GETFL`，`O_CLOEXEC` 落到 fd 位图（`pipe2_01/02` 通过）；`O_DIRECT` 接受但不实现 packet 模式 |
| `getdents64` | 基本目录遍历可用；d_type/d_off、边界与错误语义未完全对齐 |
| `newfstatat` | 基本 stat 可用；dirfd/坏地址错误码不精确 |
| `readlinkat` | 仅 `/proc/self/fd/N` + 文件系统 readlink；无 `AT_SYMLINK_NOFOLLOW` 等语义 |
| `faccessat` / `faccessat2` | dirfd 非目录改返 `ENOTDIR`（`faccessat02` 通过）；仍忽略 mode/flags，无权限模型 |
| `mkdirat` | dirfd/umask 已生效；权限位仍未落地 |
| `unlinkat` | 仅支持 `AT_REMOVEDIR`；空路径/ENAMETOOLONG/权限等语义缺失 |
| `renameat` / `renameat2` | 同挂载内可用，跨挂载 `EXDEV`；`renameat2` 仅接受 flags=0 |
| `chdir` | 普通文件返回 `ENOTDIR`；路径改为流式规范化（`chdir04` 通过），cwd 缓冲仍限 `TASK_CWD_LEN` |
| `sendfile` | in_fd 必须是普通文件（否则 `EINVAL`）；out_fd 按 fd 对象分发到文件/管道/控制台；offset 经用户指针拷贝。文件位置语义未逐条对齐（未复测 `sendfile02`） |
| `ioctl` | 只覆盖 TTY（TCGETS/TCSETS/TIOCGWINSZ/TIOCGPGRP…）、FIONBIO、dma-buf；其余 `ENOTTY` |

**内存（4）**：`mmap`（`prot` 完全忽略；文件映射是立即拷贝，`MAP_SHARED` 不回写；
`MAP_FIXED` 不先 unmap 旧映射）；`munmap`（要求 addr 页对齐，边界语义简化）；
`mprotect`（PROT_NONE 只保留 VA、不建 PTE；升级为可读写时补零页，降为 PROT_NONE
时 unmap。但页表项没有真正的 RO/RX 权限位，`mmap` 的 `prot` 仍被忽略）；
`mremap`（原地扩/缩、`MREMAP_MAYMOVE`、`MREMAP_FIXED`、`MREMAP_DONTUNMAP`；
只按匿名私有映射处理，文件/共享 VMA 的完整语义未建模）。

**信号 / 事件（6）**：`rt_sigaction`（无 siginfo / `SA_SIGINFO`，且 struct 直接
裸写用户指针）、`ppoll`/`pselect6`（sigmask 忽略、事件位有限）、
`epoll_ctl`（重复 ADD/非法 fd 错误码不全）、`epoll_pwait`（同上）；
`sigaltstack`（记录/返回每任务的备用栈、SS_DISABLE；信号投递还没有真正切到
`ss_sp`，`SA_ONSTACK` 的栈切换未接）。

**系统信息 / 时间（7）**：`clock_gettime`（忽略 clockid，全部返回 realtime）、
`getrusage`（who 参数已校验、utime/stime 实时；但只填自身）、
`uname`（坏地址已返回 EFAULT，`uname02` 通过）、
`sysinfo`（多数字段为 0/估算）、`getrandom`（LCG，忽略 flags 与阻塞语义）、
`futex`（仅 `FUTEX_WAIT`/`FUTEX_WAKE`；`FUTEX_LOCK_PI` 等显式返回 `ENOTSUP`，让 musl/uWSGI 走非 PI 的 robust mutex）、
`prctl`（PDEATHSIG/DUMPABLE/NAME/NO_NEW_PRIVS 已实现；未实现选项返回 EINVAL）。

**网络（16）**：`socket`, `socketpair`, `bind`, `listen`, `accept`, `accept4`,
`connect`, `getsockname`, `getpeername`, `sendto`, `recvfrom`, `sendmsg`,
`recvmsg`, `setsockopt`, `getsockopt`, `shutdown`。支持 AF_INET 和只读的 AF_NETLINK（NETLINK_ROUTE）；`SOCK_STREAM`/`SOCK_DGRAM`
之外新增 `SOCK_RAW + IPPROTO_ICMP`（ping）。`sendmsg/recvmsg` 支持 iovec 聚合/
散开（≤16 个 iovec、单次 ≤256 KiB），`setsockopt/getsockopt` 的 optval 已改为
先拷进内核再处理；`bind/getsockname/getpeername` 的 sockaddr 仍是裸用户指针；
`socket()` 不处理 `SOCK_CLOEXEC`；`accept4()` 只处理 `SOCK_NONBLOCK`。
`socketpair()` 已不再是桩，但仍属“不完整”：只支持 `socketpair()` 本身，
没有 `socket(AF_UNIX)` + bind/connect 的路径名 socket；AF_UNIX 两端各用
64 KiB 环形缓冲，`sendmsg/recvmsg` 也还不支持 `SCM_RIGHTS` fd 传递；
`getsockname/getpeername` 对 socketpair 仍按 `sockaddr_in` 返回 0.0.0.0:0。

### ❌ 桩（2）

| syscall | 当前行为 |
|---|---|
| `waitid` | `ENOSYS` |
| `madvise` | 直接返回 0（建议不生效） |

## 四、裸号兼容项（不计入上面的 108）

为了兼容 musl/busybox，`syscall.c` 还直接处理了一批原始 syscall 号。
按逻辑 syscall 计约 20 个（`times`、`personality` 第四轮已提升为正式入口，
不再算裸号兼容项）：

- **部分实现（3）**：`setitimer` / `getitimer`（仅 `ITIMER_REAL`，其余
  `EINVAL`；已能当 LTP 看门狗用）；`sigaltstack`（见上，已提升为正式入口）。
- **桩 / 伪实现（8）**：`sync`, `membarrier`, `msync`, `sched_setaffinity`,
  `sched_getaffinity`, `riscv_flush_icache`（以上返回 0）；`linkat`（返回
  `EPERM`）；`statfs` / `fstatfs`（硬编码 EXT4/1GB 假数据）。
- **明确未实现（2）**：`riscv_hwprobe`（`ENOSYS`）；x86 的 `symlink`
  （88 → `ENOSYS`）；aarch64/riscv 的 xattr 号段 5..14 返回 `ENOTSUP`。
- `chmod` / `fchmod` / `chown` / `fchown` / `fchmodat` / `fchownat` 已改为
  **真实写回 ext4 inode**（`ext4_mode_set` / `ext4_owner_set`）；
  `utimensat`/`futimens` 也已真实写回 atime/mtime/ctime（`ext4_time_set`），
  不再是桩。
- `mount(2)` / `umount2(2)` 已实现（2026-12）：可把 **ext4 镜像文件**挂到
  目录上（文件后端 loop 块设备），`/proc/mounts` 动态生成。只支持
  `ext4/ext2/ext3` 和 `MS_RDONLY`；`MS_REMOUNT/MS_BIND/MNT_DETACH` 等
  明确返回 `EINVAL`。细节和限制见 `docs/LWEXT4.md`「动态挂载」。

注意：`sched_setaffinity`/`sched_getaffinity` 的原始号分支把 **122/123 写反了**
（aarch64/riscv64 上 122=set、123=get），当前行为是
“set 去填 mask、get 直接返回 0”，属于待修 bug。

## 五、历史自定义 ABI（`SYS_*`，12 个）

Linux 用户程序不走这里，仅保留给早期裸机测试：

- 可用：`exit`, `yield`, `getpid`, `write`, `brk`, `execve`, `gettimeofday`
  （`sleep` 是忙等）。
- 玩具实现：`sbrk`（只改一个静态变量，不映射内存）。
- **未实现**：`open`, `close`, `read`（`read` 恒返回 0，open/close 返回 -1）。

新用户程序请直接使用 Linux ABI，不要基于这套号继续加接口。

## 六、已知风险（比“缺功能”更值得先处理）

1. **用户指针裸解引用**：`rt_sigaction`、网络 sockaddr/缓冲区、
   `set_tid_addr` 的 CTID 回写、`execve` 的路径复制等仍直接解引用来自
   `regs[]` 的地址。用户传未映射地址即可让内核态 #PF → 停机。
   规则见 `CLAUDE.md`「用户指针」一节。
2. **静默成功**：`msync/sync/membarrier/...` 返回 0 但不做事，
   比 `ENOSYS` 更难排查。新代码不要模仿这种桩。
3. ~~**`exit_group` 的兄弟线程**~~（已修复）：原来直接写 `state = DEAD`，
   对方可能正在自己的 `sched_schedule()` 里把 DEAD 覆盖回 RUNNING。
   现在走 `sched_kill_task()`：在目标核 `rq_lock` 下摘链并置 DEAD，正在
   运行的目标核会收到 resched IPI。LTP `exit_group01` 已在 SMP=4 下覆盖。
4. **`mmap` 的 `prot` 仍被忽略**：`mprotect` 现在能处理 PROT_NONE 保留区和
   升级补页，但页表项没有 RO/RX 权限位，等于仍没有完整的页权限模型。

## 七、和 LTP 的关系

`tests/ltp/testcases.list` 当前 103 个用例、覆盖 66 个 syscall 目录，
三架构 SMP=1 全绿（SMP=4 只在上一轮 79 个用例时跑过）。覆盖的 66 个目录
绝大多数落在“完整/不完整”两档；桩基本没有专门用例（`waitid` 曾导致内核
崩溃，现在只保留“不崩”的记录）。清单里逐条记录了“试过但过不了”的原因，见
`tests/ltp/testcases.list` 和 `docs/tests/LTP_GUIDE.md`。

## 八、建议的优先级

1. **安全类**：把剩余用户指针全部改成 `copy_to/from_user_bytes`（网络、
   sigaction、CTID、execve path）。这类问题能让普通用户程序打挂整机。
2. **剩余的静默成功**：`madvise` 至少改成 `ENOSYS` 或真实现；裸号兼容项里的
   `msync/sync` 同理。
3. **文件错误语义**：目录 `read/write` 的 EISDIR、`faccessat` 的 mode、
   `sendfile` 的 offset/文件位置逐条对齐 —— 都是 LTP 现成能测的。
4. **时间**：`clock_gettime` 支持 MONOTONIC；`nanosleep` 已真睡眠但精度
   受 100Hz tick 限制。
5. **网络**：`sendmsg/recvmsg` 和 `socketpair` 已补；下一步是
   `SCM_RIGHTS`（nginx master/worker 传监听 fd）、`AF_UNIX` 路径名 socket，
   并把 `bind/getsockname/getpeername` 的 sockaddr 改成经
   `copy_*_user_bytes` 访问。

---
**更新时间**: 2026-12-05
