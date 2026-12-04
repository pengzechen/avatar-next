# `pip install uwsgi` 的六连修（execve 参数、fd 池、开发头文件、robust mutex）

`pip install uwsgi` 在 Avatar 上最初报：

```
*** uWSGI compiling server core ***
[gcc] core/utils.o
[end of output]
```

没有任何 gcc 诊断；单独运行 `uwsgi --version` 的预编译包则是 SIGSEGV。
逐层拆下来是六个独立问题，前两个是**内核 bug**，后四个是 rootfs/工具链缺口。

## 1. execve 把单条参数截断到 255 字节

### 症状

uWSGI 的编译命令通过 `/bin/sh -c "gcc ..."` 传入，整条命令行是**一个
argv**（约 6 KiB）。内核 `sys_execve()` 用：

```c
static char g_exec_arg_store[CPU][128][256];
copy_string_from_user(uarg, store + n * 256, 256);
```

`copy_string_from_user()` 在 255 字节处静默截断并补 NUL。gcc 收到的是
半条 `-DUWSGI_...`，于是报：

```
gcc: fatal error: no input files
```

更隐蔽的是，同一个 per-CPU 缓冲还会被**同 CPU 上先后两个 execve** 共享：
A 进程刚拷好 argv，在 ELF 装载/文件 I/O 期间让出 CPU，B 进程的 execve
覆盖同一块缓冲，A 最终拿到 B 的 argv。实测：

```sh
gcc --version | head -1
# head: error: unrecognized command-line option '-1'
# head: fatal error: no input files
```

即 gcc 的 argv[0] 变成了 "head"、argv[1] 变成了 "-1"。

### 修复

`kernel/linux/core/proc_lifecycle.c`：

- 改为按**总字节数**限制（argv 64 KiB、envp 32 KiB），单条参数可以任意长；
- 字符串缓冲和指针数组改成每次 execve `kmalloc` 私有副本，
  `elf_setup_stack()` 把字符串写进新用户栈后立即 `kfree`；
- 参数个数上限从 128 提到 512（uWSGI 链接命令有 149 个参数）；
- 超限返回 `E2BIG`，不再静默截断。

`kernel/linux/exec/exec.c` 的 `elf_setup_stack()` 同步把 `av_uaddr[]`/
`ev_uaddr[]` 从内核栈（16 KiB）移到 kmalloc，并给用户栈加边界检查。

## 2. 全局 fd 池只有 128，`ld` 链接时耗尽

### 症状

uWSGI 的链接命令包含约 150 个 `.o`：

```
/usr/bin/.../ld: cannot find core/utils.o: No file descriptors available
...
*** error linking uWSGI ***
```

`TASK_MAX_FD` 是 256，但全局 `FD_POOL_SIZE` 只有 128，链接器同时打开的
输入文件就把它耗尽了。

### 修复

`kernel/linux/fs/fd/fd_pool.h` 的 `FD_POOL_SIZE` 从 128 提到 **512**。
每个 `fd_obj_t` 约 600 字节，512 个约 300 KiB BSS。

## 3. rootfs 缺 `linux-headers`

Alpine GCC overlay 只装 `gcc g++ musl-dev binutils make`，没有
`/usr/include/linux/limits.h`：

```
./uwsgi.h:238:10: fatal error: linux/limits.h: No such file or directory
```

修复：`tools/make_gcc_dev_overlay.sh` 的 apk add 增加 `linux-headers`。

## 4. rootfs 缺 Python 开发头文件和 `python3-config`

`pip install uwsgi` 要编译 Python 插件，需要 `Python.h` 和
`python3-config`；原来的 Python overlay 只装运行时。

修复：`tools/make_python_dev_overlay.sh` 的 apk add 增加 `python3-dev`。

另外 `python3-config` 依赖 `dirname`/`which`/`readlink`，而 busybox applet
列表里没有它们，`--includes` 会输出 `-I/include/python3.12`（少 `/usr`）。
`tools/make_rootfs.sh` 增加：

```
dirname basename readlink realpath which
```

## 5. robust mutex 探测：`FUTEX_LOCK_PI` 返回 ENOSYS，uWSGI 直接 exit(1)

### 症状

uWSGI 启动到：

```
lock engine: pthread robust mutexes
unable to set PTHREAD_PRIO_INHERIT
```

然后退出。

musl 的 `pthread_mutexattr_setprotocol()` 用 `FUTEX_LOCK_PI` 探测内核，
把探测结果原样返回；`pthread_mutexattr_setrobust()` 用
`get_robust_list` 探测。我们的 futex 只支持 WAIT/WAKE，探测得到
`ENOSYS`。uWSGI 只把 **ENOTSUP** 当作非致命：

```c
switch (ret) {
case ENOTSUP:
    break;          // 非致命
default:
    exit(1);        // ENOSYS 走这里
}
```

### 修复

- `kernel/linux/core/futex.c`：`FUTEX_LOCK_PI`/`FUTEX_UNLOCK_PI`/
  `FUTEX_TRYLOCK_PI` 返回 `-ENOTSUP`（明确表示不做 PI，而不是 ENOSYS）。
- 新增 `get_robust_list`（asm-generic 100，x86_64 274）：
  `kernel/linux/core/resource.c` 把 `task_t.robust_list` 原样返回。
  musl 看到返回 0 后 `setrobust()` 成功，uWSGI 使用**非 PI 的 robust
  mutex**；正常持锁线程不异常死亡的场景走 FUTEX_WAIT/WAKE，与普通
  mutex 相同。

验证：

```sh
/tmp/pi
# setprotocol=95 ENOTSUP=95 EINVAL=22
# setrobust=0
```

## 6. `SOCK_SEQPACKET` socketpair 与 ephemeral port

uWSGI 的 gateway 用 `socketpair(AF_UNIX, SOCK_SEQPACKET)` 做内部订阅管道；
`core/gateway.c` 是编译期 `#if` 选类型，失败**不会**回退到 DGRAM：

```
socketpair(): Socket type not supported [core/gateway.c line 40]
```

修复：`ksock_pair()` 接受 `SOCK_SEQPACKET`，复用 DGRAM 的带长度前缀报文
路径；`getsockopt(SO_TYPE)` 返回 5。

同时 `ksock_bind(..., port=0)` 以前把 `local_port` 记成 0，
`getsockname()` 也返回 0。uWSGI 的 `--http` 模式靠 getsockname 拿到
worker 的自动端口再告诉 http 路由进程；修复后日志显示真实端口：

```
uwsgi socket 0 bound to TCP address 127.0.0.1:49153 (port auto-assigned)
```

## 验证

修复后 guest 内：

```sh
pip install uwsgi
# Successfully built uwsgi
# Successfully installed uwsgi

uwsgi --http-socket 127.0.0.1:18091 --wsgi-file /tmp/wsgi.py \
      --master --processes 1 --daemonize /tmp/uwsgi.log
python3 -c 'import urllib.request; \
  print(urllib.request.urlopen("http://127.0.0.1:18091/").read().decode())'
# hello-uwsgi
```

`--http`（独立 http 路由进程）仍会超时，worker 已绑定真实端口但请求没有
被转发；`--http-socket` 可用。该模式不依赖 AF_UNIX 路径名 socket，适合
作为当前推荐跑法。

## 相关文件

- `kernel/linux/core/proc_lifecycle.c` — argv/envp 拷贝
- `kernel/linux/exec/exec.c` — 初始栈边界
- `kernel/linux/fs/fd/fd_pool.h` — FD_POOL_SIZE
- `kernel/linux/core/futex.c`、`resource.c` — PI/robust 探测
- `kernel/linux/net/ksocket.c` — SEQPACKET、getsockname
- `tools/make_{gcc,python}_dev_overlay.sh`、`tools/make_rootfs.sh`

## 升级/复验步骤

这次改了 `include/` 下的头（`syscall_internal.h`、`fd_pool.h` 等），
按项目约定必须 clean 全量重编，不能只 `make`：

```bash
make PLATFORM=qemu-virt-x86_64 clean

# 重新生成含 linux-headers / python3-dev 的 overlay
# （clean 已删除 build/gcc-dev-*、build/python-dev-*；若没 clean 且
#   已有旧 overlay，需要 GCC_DEV_FORCE=1 / PYTHON_DEV_FORCE=1）
make PLATFORM=qemu-virt-x86_64 GCC_DEV=1 PYTHON_DEV=1 rootfs
make PLATFORM=qemu-virt-x86_64 GCC_DEV=1 PYTHON_DEV=1 kernel

# 然后 run-fs / run-net 启动新内核
```

guest 内：

```sh
pip install uwsgi
uwsgi --version          # 2.0.31
```

## 构建陷阱：为什么会出现 `vfs_file_matches_socket` 的 #PF

`FD_POOL_SIZE` 从 128 改成 512 之后，如果**只重编了改过的 .c、没有
clean**，会出现：

- `kernel/linux/fs/fd/fd_pool.c` 仍是旧编译产物，
  `g_fd_pool[]` 只有 128 项；
- `kernel/linux/net/ksocket.c`、`eventfd.c` 等已经按 512 编译，
  `ksock_notify_epoll()` 循环到 512。

循环越界读到 BSS 里的 `0xffffffffffffffff`，在 lwIP 收包回调里就是：

```
=== BACKTRACE (fault) [C0 'net-poll' id=5] ===
  #0  vfs_file_matches_socket+0x7
  #1  tcp_input+0xdd2
  ...
CR2 (fault addr) = 0xffffffffffffffff
```

用 `nm -S kernel_x86_64.elf | grep g_fd_pool` 可以确认：旧产物是
`0x13800`（128 × 624），干净产物是 `0x4e000`（512 × 624）。

防御性修复：新增 `fd_pool_capacity()`，`ksock_notify_epoll()`、
`eventfd_notify()`、`pty_notify_epoll()` 都改用这个函数取循环上界，
保证"数组尺寸"和"循环边界"来自同一个编译单元。但 512 个槽位的
功能仍要求 clean 重编，否则池还是 128，`ld` 依然可能报
`No file descriptors available`。

**改 `FD_POOL_SIZE` 之后必须 clean。**
