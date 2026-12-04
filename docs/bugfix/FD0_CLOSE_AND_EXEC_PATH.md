# fd 0/1/2 关闭复用 + execve 路径安全

支撑 Redis（以及所有用 `&` 起后台服务的程序）时踩到的两个内核问题。

## 1. `close(0)` 不释放 fd 0，busybox ash 的后台任务起不来

### 症状

```sh
sh -c 'echo one & wait'
# one 不打印
# sh: can't open '/dev/null': No error information
```

Redis 用 `redis-server ... &` 启动时也起不来。

### 根因

busybox ash 启动后台任务时：

```c
close(0);
if (open("/dev/null", O_RDONLY) != 0)
    error("can't open /dev/null");
```

它**断言 open 必须返回 0**。内核原来把 fd 0/1/2 当作"隐式 UART 控制台"：
`fd_table[0] == -1` 时 `close(0)` 直接返回成功但什么也不做，
`task_alloc_fd()` 又从 fd 3 开始找空闲槽。于是 `open("/dev/null")` 返回 3，
ash 以为打开失败，杀掉后台子 shell。报错里的 "No error information" 是因为
errno 其实是 0。

### 修复

`files_struct_t` 增加 `fd_console_closed` 位图（只关心 bit 0..2）：

- `close(0/1/2)`：第一次成功并置位；再次 close 返回 `EBADF`；
- `task_alloc_fd()`：bit 置位的 0/1/2 视为真正的空闲槽，`open/dup` 会按
  Linux 的最小 fd 语义复用，并在分配时清位；
- `read(0)` / `write(1/2)` / `fd_poll`：位图置位时返回 `EBADF`/无事件，
  不再回落到隐式控制台；
- `fork`/线程 clone/`FD_CLOEXEC` 清理同步复制/更新这个位图。

验证：

```c
close(0);
open("/dev/null", O_RDONLY);   // 返回 0
open("/dev/null", O_RDONLY);   // 返回 3
```

```sh
sh -c 'echo one & wait'        # 打印 one
```

## 2. `execve` 的 pathname 裸解引用坏指针

### 症状

Redis 的某个 exec 路径把 `pathname=0xa` 传进内核，`resolve_path()` 直接解引用
用户指针，内核 `#PF`：

```
=== BACKTRACE (fault) ===
  #0  resolve_path+0xf
  #1  execve_handler+0x26
CR2 = 0xa
```

### 修复

`sys_execve()` 在 `resolve_path()` 之前用 `copy_string_from_user()` 把
pathname 拷进 `char kpath[512]`，坏指针返回 `EFAULT`，不再打挂内核。

同时 `copy_string_from_user()` 自己补了**起始页**的映射检查：原来的逐页
检查只在 `i` 走到页边界时触发，`0xa` 这种非页对齐的坏指针第一页永远不会被
检查，直接 `kbuf[0] = ustr[0]` 就是内核态 #PF。`copy_string_to_user()` 同样
补了。

## 3. x86_64 `madvise` 映射

`pip install pandas` 日志里的 `Unknown syscall: 28` 是 x86_64 的 `madvise`
没进翻译表。现在 `case 28 → LINUX_SYS_MADVISE`（内部 233，仍是静默成功桩，
见 `docs/SYSCALL_IMPLEMENTATION.md`）。

## 相关文件

- `include/fs/process_fs.h`、`kernel/linux/fs/process/process_fs.c`
- `kernel/linux/fs/fd/fd_pool.c`、`kernel/linux/fs/file/file_ops.c`、
  `kernel/linux/fs/file/file_io.c`、`kernel/linux/io/epoll.c`
- `kernel/linux/core/proc_lifecycle.c`、`kernel/linux/fs/path/path.c`
- `kernel/linux/exec/exec.c`（CLOEXEC 关 fd 0/1/2 时同步位图）
