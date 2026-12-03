# SMP：dropbear SSH 在 SMP=4 下卡死 / 连接若干次后拒绝服务

**日期**: 2026-12-04
**影响架构**: aarch64 / riscv64 / x86_64（SMP>1；SMP=1 正常）
**严重性**: 高（SSH 能建立 TCP、但永远等不到 banner；多次重连后 sshd 不再接受新连接）
**触发条件**: `SMP=4` 启动 rootfs，`/etc/rcS` 拉起 dropbear，然后从宿主
`ssh -p <port> root@127.0.0.1`；或反复 `nc -z` 连 22 端口

---

## 一、症状

SMP=4 下 SSH 有三种表现，取决于时序：

1. **aarch64**：TCP 连上后客户端停在
   `Local version string SSH-2.0-OpenSSH...`，收不到 dropbear banner；
2. **x86_64**：能过 KEX，停在 `SSH2_MSG_EXT_INFO received` 之后；
3. **反复重连后**：`nc 127.0.0.1 22` 能 `succeeded`，但 SSH 永远
   `Connection timed out during banner exchange`；串口里可见
   `[clone] no free task slots`，或 dropbear 的
   `Exit before auth ... Exited normally` 不再出现。

SMP=1 下同一镜像正常。

## 二、根因（四个独立问题，都是 SMP 才现形）

### 1. lwIP raw API 被多核并发调用

`kernel/net/lwip_port/lwipopts.h` 是 `NO_SYS=1` + `SYS_LIGHTWEIGHT_PROT=0`，
lwIP 的 memp/pbuf 池、TCP PCB 链表、超时链表全是全局状态，**完全不是线程
安全的**。但内核里有两类调用者：

- `net-poll` 任务（`net_poll_once()` → `ethernet_input` / `tcp_input` / 回调）；
- 用户进程的系统调用路径（`kernel/linux/net/ksocket.c` 的
  `tcp_write` / `tcp_output` / `tcp_close` / `pbuf_*` / `udp_sendto`）。

SMP=1 时二者被调度串行化；SMP>1 时真正并发，lwIP 内部链表会被写坏。
修复：`net_core_lock()` / `net_core_unlock()`（可重入睡眠 mutex，见
`include/net/net.h`），`net_poll_once()` 和 ksocket 的每个公开 API 都在锁内。

### 2. ksocket 的丢唤醒（lost wakeup）

旧代码等 recv/send 条件时：

```c
sk->blocked_task = task_current();   /* 先发布 */
task_block(NULL);                    /* 后置 BLOCKED */
```

如果另一个核的收包回调正好落在两步之间，`ksock_unblock()` 会调用
`task_unblock()`，而 `sched_unblock()` 看到 `state != TASK_BLOCKED` 就直接
返回 —— 唤醒丢失，任务随即在 `task_block()` 里永久睡死。aarch64/x86 的
SSH 卡在 banner / EXT_INFO 后面就是这个窗口。

修复（`kernel/linux/net/ksocket.c`）：`ksock_wait()` 在持 `net_core_lock()`
时先置 `cur->state = TASK_BLOCKED`、再发布 `blocked_task`，然后才放锁；
`ksock_unblock()` 也在同一把锁下。条件检查、发布、睡眠三者由锁串起来。

### 3. 子进程退出不投递 SIGCHLD，dropbear 的僵尸/句柄越积越多

`notify_parent_wait()` 原来只唤醒“正阻塞在 `wait4` 里”的父进程，**不给父
进程投递 SIGCHLD**。dropbear 装了 SIGCHLD handler，但平时阻塞在 `select`
里，于是：

- 每个 TCP 连接 fork 出来的 pre-auth 子进程退出后没人 `waitpid`，任务槽
  变成僵尸（`TASK_MAX=64`）；
- 僵尸的 `files` / fd / `ksock` 不释放（`KSOCK_MAX=32`）；
- dropbear 的 `MAX_UNAUTH_PER_IP=5` 计数也清不掉，5 次之后新连接直接
  `goto out`，客户端看到的就是“TCP 连上、没有 banner”。

修复（`kernel/linux/syscall.c`）：子进程退出时按 Linux 语义给父进程
`task_send_signal(parent, SIGCHLD)`（线程组内的线程除外，`tgid != id`）。
dropbear 的 select 循环会因 `EINTR` 返回并执行 handler → `waitpid` 收尸。

### 4. 对已断开的连接写 banner 会永久等发送窗口

pre-auth 子进程启动后先写 SSH banner。如果客户端在 banner 之前就关了
（`nc -z`、超时被杀），`tcp_sndbuf()` 可能为 0，`ksock_send()` 就睡在
“等发送缓冲”上；FIN 回调只置了 `recv_eof`，不会让发送方返回。子进程
于是永久阻塞，又占住一个任务/ksock（回到问题 3）。

修复：`ksock_send()` 在 `sndbuf == 0` 时先检查 `recv_eof`，对端已关闭
就返回 `-EPIPE`，让 dropbear 退出。

## 三、验证

三架构都用 `SMP=4` 重新编译，rootfs 不变：

```bash
make PLATFORM=qemu-virt-aarch64 SMP=4 kernel
make PLATFORM=qemu-virt-riscv64 SMP=4 kernel
make PLATFORM=qemu-virt-x86_64  SMP=4 kernel
```

- 三个 guest 的串口都出现 `SMP: 4/4 CPU(s) online`；
- 每个架构连续执行 5 次
  `ssh root@127.0.0.1 '<cmd>'` 都返回命令输出并且 `exit=0`；
- `ssh -tt` 交互式 PTY 能进 `~ #`、执行 `echo`、`exit`，连接干净关闭。

## 四、已知残留（未在本修复中解决）

**`nc -z` / 端口扫描式的短连接风暴**仍可能把 lwIP 的
`tcp_active_pcbs` 写成自环（`pcb->next == pcb`，state=SYN_RCVD）。一旦
发生，`tcp_input()` 的链表遍历永远不结束，net-poll 会一直占着
`net_core_lock`，所有 socket 系统调用跟着卡死；同时 dropbear 的
`MAX_UNAUTH_PER_IP=5` 被几个卡住的 pre-auth 子进程占满，新 SSH 就只剩
“TCP 连上、没有 banner”。

实测区分得很清楚：

- **正常 SSH 重连**（客户端读 banner、发 KEX、正常 FIN）：连续 5 次、
  甚至 3 次被 `timeout` 杀掉的会话，子进程都正常退出，不命中；
- **`nc -z` 式连接**（连上立刻 RST、从不读 banner）：单次 80~200 个
  突发可以命中。

这是 lwIP PCB 生命周期与我们的 accept/abort 路径之间的残留问题，需要
单独定位（候选方向：accept 回调里 `tcp_abort()` 与 `tcp_input()` 的
`tcp_input_pcb` 生命周期、或 ksock 池满时的 abort 路径）。在修掉之前，
如果 guest 出现“所有网络 syscall 都卡住”，重启 guest 即可；不要用
`nc -z` 风暴压测 SSH 端口。

## 五、改动文件

- `include/net/net.h`、`kernel/net/net.c`：`net_core_lock/unlock`
- `kernel/linux/net/ksocket.c`：全局锁、`ksock_wait()`、EPIPE
- `kernel/linux/syscall.c`：SIGCHLD 投递
- `docs/NETWORK.md`：SMP=4 说明与残留限制
