# 阻塞 socket 收不到信号：ping 只发一包、Ctrl+C 停不掉

**日期**: 2026-12-04
**影响架构**: aarch64 / riscv64 / x86_64（与架构无关）
**严重性**: 中高（交互式程序无法被 Ctrl+C 终止；依赖 SIGALRM 节奏的程序停摆）
**触发条件**: `ping <host>`（不带 `-c`）；或任何阻塞在 `recvfrom`/`recv` 的用户态
程序按 Ctrl+C

---

## 一、症状

```
/ # ping 192.168.7.2
PING 192.168.7.2 (192.168.7.2): 56 data bytes
64 bytes from 192.168.7.2: seq=0 ttl=255 time=0.521 ms
（之后没有任何输出，Ctrl+C 无反应）
```

- 只发出 `seq=0` 一包，不继续发；进程也不退出。
- **Ctrl+C 停不掉**，只能等其它任务/重启。
- 带 `-c 1` 是正常的：收到第一个回包后 `pingcount` 已满足，busybox 直接
  `break` 出接收循环，不依赖信号。

## 二、根因（两个环节叠在一起）

### 1. busybox ping 的“下一包”是 SIGALRM 驱动的

`sendping4()` 每发一包就 `setitimer(ITIMER_REAL, ...)`；SIGALRM handler
（`sp`）里再调 `sendping4()` 发下一包。不带 `-c` 时主循环一直阻塞在
`recvfrom()` 里等回包。也就是说：

> 没有 SIGALRM，就没有 `seq=1`；没有 SIGINT，就停不下来。

### 2. 内核的信号只唤醒 nanosleep，不唤醒 socket 等待者

原来的 `task_send_signal()` 只在 `sleep_expire_ns != 0`（nanosleep）时
`task_unblock()`：

```c
if (t->sleep_expire_ns != 0 && t->state == TASK_BLOCKED)
    task_unblock(t);
```

而 socket 的睡眠点是 `ksock_wait()` 里的 `sched_schedule()`，`sleep_expire_ns`
是 0。于是 SIGALRM / SIGINT 只被记进 `pending_sigs`，任务继续睡：

- SIGALRM 投递不了 → 不发下一包 → 卡在 seq=0；
- SIGINT 投递不了 → Ctrl+C 没反应。

信号真正投递发生在 **syscall 返回用户态之前**（`deliver_pending_signals()`），
但任务永远回不到那里，所以 pending 位永远只是 pending。

### 3. 还有一个“置 BLOCKED 之前”的窗口

即使在 `task_send_signal()` 里改成唤醒 `TASK_BLOCKED`，仍有窗口：

```
检查 pending（无） → 信号到达（state 还不是 BLOCKED，不唤醒） → 置 BLOCKED → 睡死
```

所以等待点自己也要复查一次。

## 三、修复

### 1. `task_send_signal()` 唤醒会被真正投递的信号

`kernel/linux/core/signal.c`：

```c
if (t->state == TASK_BLOCKED &&
    (t->sleep_expire_ns != 0 || task_signal_pending_effective(t)))
    task_unblock(t);
```

只醒“会真正投递”的信号（SIG_IGN、默认忽略的 SIGCHLD/SIGCONT/SIGWINCH 等
不算），判据与 `deliver_pending_signals()` 一致，避免无意义唤醒和抖动。

### 2. `ksock_wait()` 返回 EINTR，并处理置状态前的窗口

`kernel/linux/net/ksocket.c`：

- 返回值从 `void` 改成 `bool`（true = 被有效信号打断）；
- 置 `TASK_BLOCKED` 后如果发现已有有效信号，先 `task_unblock(cur)`，
  再照常走 `sched_schedule()` 让状态收敛。**不要手改 `cur->state`** ——
  并发唤醒可能已经留下 `wake_pending`，手改成 RUNNING 会导致之后重复入队；
- `sched_schedule()` 返回后清 `blocked_task`，再查一次 pending。

### 3. 六个等待点返回 `-EINTR`

`accept` / `connect` / `send` / `recv` / `recvfrom` / raw `recvfrom` 六处
`ksock_wait()` 调用全部改为：

```c
if (ksock_wait(sk)) {
    ret = -4; /* EINTR */
    goto out;
}
```

TCP `send` 已经发出部分数据时返回**已发送字节数**（Linux 语义），不丢进度。

没有实现 SA_RESTART：被信号打断的阻塞 syscall 一律返回 `EINTR`。

## 四、验证

```
/ # ping 192.168.7.2
PING 192.168.7.2 (192.168.7.2): 56 data bytes
64 bytes from 192.168.7.2: seq=0 ttl=255 time=5.026 ms
64 bytes from 192.168.7.2: seq=1 ttl=255 time=0.504 ms
64 bytes from 192.168.7.2: seq=2 ttl=255 time=0.325 ms
...（每秒一包，直到 Ctrl+C）
8 packets transmitted, 8 packets received, 0% packet loss
round-trip min/avg/max = 0.286/0.937/5.026 ms
/ # echo AFTER_CTRL_C
AFTER_CTRL_C
```

- 连续发包恢复：证明 SIGALRM → EINTR → handler 重发这条链是通的；
- Ctrl+C 打印统计并回到 shell：证明 SIGINT 能打断阻塞的 `recvfrom`；
- 三架构（aarch64 / riscv64 / x86_64）clean build 通过。

> 外网 ICMP 回包仍取决于宿主是否允许 QEMU(slirp) 发 ICMP，见
> `docs/NETWORK.md`「DNS 与 ping」。本修复只解决“信号打断阻塞 socket”，
> 不改变宿主权限限制。

## 五、边界与后续

- **其它阻塞点**（mutex / completion / wait4 等）现在也可能被有效信号唤醒；
  它们的等待循环必须重新检查条件后再睡。如果某处需要“不可打断”，应显式
  引入 `TASK_UNINTERRUPTIBLE` 一类标记，当前还没有。
- **新增阻塞 socket 等待点时，必须处理 `ksock_wait()` 的 bool 返回值**，
  否则 Ctrl+C 会重新变成“按了没反应”。
- 这不是完整的 Linux 信号重启语义：未实现 `SA_RESTART`，也没有区分
  `EINTR` 后自动重启/返回给用户的策略。
- 之前没暴露的原因：nanosleep 有专门的 `sleep_expire_ns` 唤醒；poll/select
  自己轮询 `pending_sigs`；而 ping 的“阻塞在 recvfrom + 靠信号驱动”是第一个
  同时踩中两个条件的路径。

## 六、涉及文件

- `kernel/linux/core/signal.c` — `task_send_signal()` 的唤醒条件
- `kernel/linux/net/ksocket.c` — `ksock_wait()` 与六个阻塞等待点
- `include/linux/signal.h` — `task_signal_pending_effective()` 判据
- `kernel/linux/fs/char/tty.c` — Ctrl+C → SIGINT 的产生点（本次未改）
- `docs/NETWORK.md` — ping/DNS 的用户可见说明
