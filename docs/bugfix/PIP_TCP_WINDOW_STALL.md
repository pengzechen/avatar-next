# pip install 慢/卡住：TCP 接收窗口记账错误

## 现象（x86_64，QEMU/KVM + user-net）

在 guest 里 `pip install requests` 要几分钟，甚至看起来卡死。`/proc/syscalls`
里能看到典型的节奏：

```
read(5, ..., 0x4011) = 8045
read(5, ..., 0x20a4) = -EAGAIN
poll(...) = 1
read(5, ...) = 1440          ← 约 250ms 后
read(...) = -EAGAIN
poll(...) = 1
read(...) = 6916             ← 约 1.2s 后
```

也就是每个 TLS record 只前进 1~3 个 MSS，中间夹着 250ms / 1.2s 的空档。
网络本身不慢：从 guest 直接做 TLS GET，60KB 索引页 0.16s 就下完了。

## 根因

两个点叠加：

1. **收包回调里提前 `tcp_recved()`**

   `ksock_tcp_recv_cb()` 收到 pbuf 后立刻：

   ```c
   tcp_recved(tpcb, p->tot_len);
   ```

   lwIP 的约定是**应用把数据取走后再 `tcp_recved`**，窗口才会重新打开。
   提前 ack 等于告诉发送端“我还能收 64KB”，但应用队列 `KSOCK_RECV_QMAX`
   只有 16 个 pbuf（约 23KB），并不具备 64KB 的缓冲能力。

2. **`TCP_WND` 与队列上限不匹配**

   `net/lwip_port/lwipopts.h`：

   ```c
   #define TCP_WND       (44 * TCP_MSS)   /* 64240 */
   #define KSOCK_RECV_QMAX 16             /* ~23360，小于窗口 */
   ```

   pip/urllib3 走的是**非阻塞 SSL + poll**：TLS 需要按 record 解密，应用读得
   比线速慢一点，16 个 pbuf 很快被填满。后续段被丢或触发重传，表现为
   250ms（初始 RTO）到 1.2s（退避）的停顿。裸 TCP 大块 `recv` 因为应用
   消费快，反而看不出这个问题。

## 修复

`kernel/linux/net/ksocket.c`：

- `ksock_tcp_recv_cb()` **删除** `tcp_recved()`；
- `ksock_recv_locked()` 在 `pbuf_copy_partial()` 把数据真正 copy 给用户之后，
  按 `copied` 字节数调用 `tcp_recved()`：

  ```c
  uint16_t copied = pbuf_copy_partial(...);
  sk->recv_offset += copied;
  if (copied && sk->tcp_pcb)
      tcp_recved(sk->tcp_pcb, copied);
  ```

- `kernel/linux/net/ksocket.h`：`KSOCK_RECV_QMAX` 16 → 64，覆盖
  `TCP_WND = 44*MSS` 的满窗口，避免窗口和队列再次错位。

窗口从此跟应用消费速度对齐：应用没读，窗口就关；应用读多少，窗口开多少。
队列满时 `tcp_recv` 回调返回 `ERR_MEM`，lwIP 会把数据留在 `refused_data`，
等 `tcp_recved()` 后再投递，不再出现“提前 ack → 队满 → 丢包 → RTO”。

## 额外：pip 配置

`tools/make_rootfs.sh` 生成的 `/etc/pip.conf` 增加：

```ini
disable-pip-version-check = true
timeout = 60
```

pip 默认会在启动时访问 `pypi.org` 做版本自检；rootfs 的 `/etc/hosts` 里
`pypi.org` 固定到 Fastly 的 `151.101.0.223`，该 anycast 地址在某些网络下
不可达，会让 pip 在真正开始装包前先等 TCP 超时。禁用自检后全部走 TUNA。

## 追加：关闭连接时的 pbuf 链泄漏

下载测试继续往下跑时发现：guest 连续下第 2/3 个 wheel 就会 20s 读超时，
而 host 上同样的 URL 一直正常。根因在 `ksock_close()` 的收包队列清理：

```c
while (sk->recv_head) {
    struct pbuf *p = sk->recv_head;
    sk->recv_head = p->next;
    if (p->next)
        pbuf_ref(p->next);   /* ← 抬高 next 的 ref */
    pbuf_free(p);
}
```

`pbuf_free()` 在遇到 `ref > 1` 时会提前返回，于是 `next` 只减了引用、没有
释放；每关一个还有未读数据的 HTTPS 连接就漏掉整条 pbuf 链。几十个连接后
`PBUF_POOL` 耗尽，后续连接能三次握手但收不到数据，pip 重试/回溯最后报
`ReadTimeoutError`。

修复：直接 `pbuf_free(sk->recv_head)`（它会释放整条链），然后清零
`recv_head/recv_tail/recv_count/recv_offset`。

验证：guest 连续下载 35 个 requests wheel，每个 0.3–0.6s；修复前第 2/3 个
就 20s 超时。

## 追加 2：消费后不摘 pbuf 链，u16 长度回绕

修完窗口记账后，`numpy` 这类**大 wheel** 又暴露了一个问题：

```
Downloading numpy-2.5.5-...whl (17.1 MB)
[SSL] record layer failure (_ssl.c:2580)
```

裸 TLS 下载 numpy 的索引页（1.36 MB）也会在 5 MB 左右报同样的 SSL 错误。
原因在 `ksock_recv_locked()`：数据 copy 给用户后只推进 `recv_offset`，
却把已经消费的 pbuf 继续挂在 `recv_head` 上；应用每次 read 都
`tcp_recved()` 开窗，链就越长，而 `pbuf->tot_len` / `recv_offset` 是 **u16**。
几十 KB 后回绕，TLS 读到的 record 头就是坏的。

修复：每次 copy 后把已完整消费的前缀 pbuf 从链上摘掉并 `pbuf_free()`，
`recv_offset` 相应减少；链里只保留“应用还没读走”的数据。

验证：裸 TLS 下载 17.1 MB numpy wheel，4.67s 完成；`pip install
--no-cache-dir numpy` 17.1 MB / 1.6 MB/s / 22s，RC=0。

## 追加 3：进度条一直停在 0.0 MB

pip 的 rich 进度条在后台线程里刷新，线程用 `time.sleep()`；Python 的
`time.sleep()` 在 Linux 上走 `clock_nanosleep(CLOCK_MONOTONIC,
TIMER_ABSTIME, ...)`，而内核之前只实现了 `nanosleep`。没有
`clock_nanosleep`，`time.sleep()` 返回 `ENOSYS`，刷新线程直接死掉，于是
下载在走、进度条永远停在 `0.0/17.1 MB`。

修复：`kernel/linux/core/sched.c` 增加 `clock_nanosleep`（x86_64 230 /
aarch64/riscv64 115），`TIMER_ABSTIME` 用单调时钟换算成相对时长；把
`nanosleep` 的睡眠核心抽成 `sleep_ns()` 复用。

验证：`python3 -c "time.sleep(0.5)"` 实测 0.5s；`threading.Event().wait(0.5)`
也能按时返回（futex 之前完全忽略 timeout）。

不过 rich 的 Live 重绘在 Avatar 的串口/PTY 下仍可能只在结束时刷一次；
`/etc/pip.conf` 默认改成 `progress-bar = raw`，输出随下载递增的
`Progress N of M` 行，不依赖后台刷新线程。

## 结果

x86_64 QEMU/KVM，全新 rootfs：

```bash
pip install --no-cache-dir requests
```

- 修复前：>280s 仍未结束，TLS record 之间 250ms / 1.2s 空档；
- 修复后：**4s**，RC=0，5 个 wheel 约 660KB，正常回到 shell。

三架构 kernel 编译通过。`poll()` / `select()` 目前仍是 `task_yield()` 忙等
（CPU 100%），不是这次 pip 慢的主因，但后续可以改成带 deadline 的阻塞
或 fd waitqueue，进一步降低空闲/等待时的 CPU 占用。
