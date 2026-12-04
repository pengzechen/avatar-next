# net — C API

[← 返回总览](index.md) · 48 个函数 · 说明覆盖率 95.8%

<a id="mod-net-demo-bwtest.c"></a>

## net/demo/bwtest.c — 以太网带宽测试：UDP 丢弃式接收端 + 每秒速率统计

`net/demo/bwtest.c` · 6 个函数 · 6 个有说明 · 241 行

── 为什么用 UDP 而不是 TCP ──────────────────────────────────────────────
net/lwip_port/lwipopts.h 里
TCP_WND     = 44 * TCP_MSS = 64240 字节
TCP_SND_BUF = 32 * TCP_MSS = 46720 字节
收发窗口只有 64 KB 量级, TCP 吞吐被"在途字节数 / RTT"卡死在几 MB/s 量级 ——
拿 TCP 流去测, 量到的是窗口大小, 不是以太网和驱动本身的能力。
UDP 没有窗口也没有 ACK 往返, 才能真正把线打满, 暴露 RX 环深度,
轮询节奏, 拷贝开销这些真实瓶颈。

── 为什么直接调 kprintf 而不走 KLOG_* ───────────────────────────────────
测性能必须用 LOG=none 构建：收包热路径上的 KLOG(net/netdev.c 与
net/lwip_port/netif_avatar.c 每 32 帧各打一条)走的是 SG2002 的
同步串口路径 driver/uart/uart_dw.c 的 sg2002_dbg_putc(), 逐字节 busy-wait,
每 32 帧要阻塞 ~7.6ms, 而同样 32 帧在线上只要 3.9ms —— 日志本身就是瓶颈。
但 LOG=none 会把 KLOG_* 编译期抹成 do{}while(0), 所以本模块的统计输出
自己调 kprintf(include/klog.h), 这样 LOG=none 构建里依然可见。

── 报文格式 ────────────────────────────────────────────────────────────
每条 UDP datagram 开头 8 字节头, 其后是任意填充(内容不解析)：
offset 0..3: magic = 0x41564257 ("AVBW"), 小端
offset 4..7: seq   从 0 递增的序号, 小端
带 magic 是为了不把链路上的杂包(ARP / IPv6 / DHCP 广播)混进统计。

PC 侧(PowerShell, 无需装任何软件)：

$ip='192.168.7.1'; $port=1235; $n=50000; $size=1400
$c = New-Object Net.Sockets.UdpClient
$c.Connect($ip, $port)
$buf = New-Object byte[] $size
[BitConverter]::GetBytes([uint32]0x41564257).CopyTo($buf, 0)
$sw = [Diagnostics.Stopwatch]::StartNew()
for ($i=0; $i -lt $n; $i++) {
[BitConverter]::GetBytes([uint32]$i).CopyTo($buf, 4)
[void]$c.Send($buf, $size)
}
$sw.Stop()
$mb = $n * $size / 1MB
"发送 {0:N1} MB / {1:N2} s = {2:N2} MB/s ({3:N1} Mbps)" -f `
$mb, $sw.Elapsed.TotalSeconds, ($mb/$sw.Elapsed.TotalSeconds), `
($mb*8/$sw.Elapsed.TotalSeconds)
$c.Close()

注意：Windows 每发送一条就要做一次 sendto 系统调用, 1400 字节/包时
100 Mbps 只需要约 9000 包/秒, PowerShell 的循环开销远够用, 不会成为瓶颈。

<a id="fn-net-demo-bwtest.c-94"></a>

### `bw_rd32le`

```c
static inline uint32_t bw_rd32le(const uint8_t *p)
```

> 自动摘要（来自 `docs/api/auto_summaries.json`，不是源码中的人工注释）

按小端顺序从 4 个字节拼出 32 位整数。

**位置**：`net/demo/bwtest.c:94`

<a id="fn-net-demo-bwtest.c-99"></a>

### `bw_reset_window`

```c
static void bw_reset_window(uint64_t now_ms)
```

> 自动摘要（来自 `docs/api/auto_summaries.json`，不是源码中的人工注释）

清零当前统计窗口的包数、字节数、首末序号、乱序数与起始时间。

**位置**：`net/demo/bwtest.c:99`

<a id="fn-net-demo-bwtest.c-111"></a>

### `bw_report`

```c
static void bw_report(uint32_t window_ms)
```

> 自动摘要（来自 `docs/api/auto_summaries.json`，不是源码中的人工注释）

由窗口统计计算丢失数、MB/s、Mbps 与平均包长，并入累计值后打印一行报告。

<details>
<summary>函数内备注（2 条）</summary>

**第 118 行**

> 序号从 0 连续递增时, [first, max] 之间应有的包数减去实收即为丢失

**第 129 行**

> 先并入累计再打印 —— 否则同一行里窗口 lost 和累计 lost 会差一个窗口,
> 看起来像是&quot;丢了 14242 但累计一个没丢&quot;, 很误导。

</details>

**位置**：`net/demo/bwtest.c:111`

<a id="fn-net-demo-bwtest.c-144"></a>

### `bwtest_poll`

```c
void bwtest_poll(void)
```

> 自动摘要（来自 `docs/api/auto_summaries.json`，不是源码中的人工注释）

未运行时直接返回；距上次报告满间隔则报告并重置窗口，连续空窗口达上限后停止统计。

<details>
<summary>函数内备注（2 条）</summary>

**第 147 行（行尾）**

> 快路径：一次 load

**第 157 行**

> 空窗口：发送端可能已经停了, 连着几个空窗口就收工不再刷屏

</details>

**位置**：`net/demo/bwtest.c:144`

<a id="fn-net-demo-bwtest.c-171"></a>

### `bw_recv`

```c
static void bw_recv(void *arg, struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *addr, u16_t port)
```

> 自动摘要（来自 `docs/api/auto_summaries.json`，不是源码中的人工注释）

校验魔数后累计包数与字节数并更新序号乱序统计，首包时开启统计，最后释放 pbuf。

<details>
<summary>函数内备注（1 条）</summary>

**第 187 行**

> pbuf 可能是链式的, 用 pbuf_copy_partial 取头, 不假设内存连续

</details>

**位置**：`net/demo/bwtest.c:171`

<a id="fn-net-demo-bwtest.c-223"></a>

### `bwtest_init`

```c
void bwtest_init(void)
```

> 自动摘要（来自 `docs/api/auto_summaries.json`，不是源码中的人工注释）

创建 UDP PCB、绑定带宽测试端口并注册接收回调，失败时清理并报错。

**位置**：`net/demo/bwtest.c:223`

<a id="mod-net-demo-http_server.c"></a>

## net/demo/http_server.c

`net/demo/http_server.c` · 11 个函数 · 11 个有说明 · 284 行

<a id="fn-net-demo-http_server.c-19"></a>

### `snfmt`

```c
static int snfmt(char *buf, int size, const char *fmt, ...)
```

> 自动摘要（来自 `docs/api/auto_summaries.json`，不是源码中的人工注释）

用 my_vsnprintf 按可变参数把格式化结果写入缓冲并返回长度。

**位置**：`net/demo/http_server.c:19`

<a id="fn-net-demo-http_server.c-98"></a>

### `build_response`

```c
static void build_response(http_conn_t *c)
```

> 自动摘要（来自 `docs/api/auto_summaries.json`，不是源码中的人工注释）

以内嵌首页为响应体，生成 200 响应头与长度，并把连接状态置为发送头部。

**位置**：`net/demo/http_server.c:98`

<a id="fn-net-demo-http_server.c-116"></a>

### `conn_try_send`

```c
static void conn_try_send(struct tcp_pcb *tpcb, http_conn_t *c)
```

> 自动摘要（来自 `docs/api/auto_summaries.json`，不是源码中的人工注释）

按发送缓冲分块写响应头与响应体，全部写完则关闭连接，无空间则等下次回调继续。

**位置**：`net/demo/http_server.c:116`

<a id="fn-net-demo-http_server.c-158"></a>

### `conn_close`

```c
static void conn_close(struct tcp_pcb *tpcb, http_conn_t *c)
```

> 自动摘要（来自 `docs/api/auto_summaries.json`，不是源码中的人工注释）

先清空 TCP 的 arg、recv、sent、err 回调，再释放连接槽并关闭 PCB。

**位置**：`net/demo/http_server.c:158`

<a id="fn-net-demo-http_server.c-168"></a>

### `http_sent`

```c
static err_t http_sent(void *arg, struct tcp_pcb *tpcb, u16_t len)
```

> 自动摘要（来自 `docs/api/auto_summaries.json`，不是源码中的人工注释）

发送缓冲出现空位时继续推进该连接的响应发送。

**位置**：`net/demo/http_server.c:168`

<a id="fn-net-demo-http_server.c-178"></a>

### `http_recv`

```c
static err_t http_recv(void *arg, struct tcp_pcb *tpcb, struct pbuf *p, err_t err)
```

> 自动摘要（来自 `docs/api/auto_summaries.json`，不是源码中的人工注释）

出错或空 pbuf 时关闭连接，否则确认接收、生成固定首页响应并开始发送。

**位置**：`net/demo/http_server.c:178`

<a id="fn-net-demo-http_server.c-203"></a>

### `http_err`

```c
static void http_err(void *arg, err_t err)
```

> 自动摘要（来自 `docs/api/auto_summaries.json`，不是源码中的人工注释）

释放出错连接对应的连接槽。

**位置**：`net/demo/http_server.c:203`

<a id="fn-net-demo-http_server.c-215"></a>

### `conn_alloc`

```c
static http_conn_t *conn_alloc(void)
```

> 自动摘要（来自 `docs/api/auto_summaries.json`，不是源码中的人工注释）

寻找空闲连接槽，标记占用、清零并置为接收请求状态，无空闲则返回 NULL。

**位置**：`net/demo/http_server.c:215`

<a id="fn-net-demo-http_server.c-228"></a>

### `conn_free`

```c
static void conn_free(http_conn_t *c)
```

> 自动摘要（来自 `docs/api/auto_summaries.json`，不是源码中的人工注释）

由连接指针计算槽位下标并清除其占用标记。

**位置**：`net/demo/http_server.c:228`

<a id="fn-net-demo-http_server.c-237"></a>

### `http_accept`

```c
static err_t http_accept(void *arg, struct tcp_pcb *newpcb, err_t err)
```

> 自动摘要（来自 `docs/api/auto_summaries.json`，不是源码中的人工注释）

分配连接槽并为新 PCB 注册 recv、sent、err 回调，无槽时中止连接。

**位置**：`net/demo/http_server.c:237`

<a id="fn-net-demo-http_server.c-258"></a>

### `http_server_init`

```c
void http_server_init(void)
```

> 自动摘要（来自 `docs/api/auto_summaries.json`，不是源码中的人工注释）

清空连接表，创建并绑定 HTTP 端口的 TCP PCB，转为监听并注册 accept 回调。

**位置**：`net/demo/http_server.c:258`

<a id="mod-net-demo-tcp_echo.c"></a>

## net/demo/tcp_echo.c

`net/demo/tcp_echo.c` · 4 个函数 · 4 个有说明 · 88 行

<a id="fn-net-demo-tcp_echo.c-13"></a>

### `echo_recv`

```c
static err_t echo_recv(void *arg, struct tcp_pcb *tpcb, struct pbuf *p, err_t err)
```

> 自动摘要（来自 `docs/api/auto_summaries.json`，不是源码中的人工注释）

对端关闭时关闭连接；否则确认接收数据并逐 pbuf 回写，最后 output 并释放。

**位置**：`net/demo/tcp_echo.c:13`

<a id="fn-net-demo-tcp_echo.c-44"></a>

### `echo_err`

```c
static void echo_err(void *arg, err_t err)
```

> 自动摘要（来自 `docs/api/auto_summaries.json`，不是源码中的人工注释）

打印连接被中止的警告日志。

**位置**：`net/demo/tcp_echo.c:44`

<a id="fn-net-demo-tcp_echo.c-50"></a>

### `echo_accept`

```c
static err_t echo_accept(void *arg, struct tcp_pcb *newpcb, err_t err)
```

> 自动摘要（来自 `docs/api/auto_summaries.json`，不是源码中的人工注释）

为新连接注册接收与错误回调并打印已接受连接的日志。

**位置**：`net/demo/tcp_echo.c:50`

<a id="fn-net-demo-tcp_echo.c-64"></a>

### `tcp_echo_init`

```c
void tcp_echo_init(void)
```

> 自动摘要（来自 `docs/api/auto_summaries.json`，不是源码中的人工注释）

创建绑定 1234 端口的 TCP PCB，转为监听并注册 accept 回调，失败时关闭并报错。

**位置**：`net/demo/tcp_echo.c:64`

<a id="mod-net-lwip_port-netif_avatar.c"></a>

## net/lwip_port/netif_avatar.c

`net/lwip_port/netif_avatar.c` · 3 个函数 · 3 个有说明 · 115 行

<a id="fn-net-lwip_port-netif_avatar.c-18"></a>

### `avatar_linkoutput`

```c
static err_t avatar_linkoutput(struct netif *netif, struct pbuf *p)
```

> 自动摘要（来自 `docs/api/auto_summaries.json`，不是源码中的人工注释）

把 pbuf 链拷贝进栈上帧缓冲，超长返回 ERR_BUF，否则交 netdev_send 发送并映射错误码。

**位置**：`net/lwip_port/netif_avatar.c:18`

<a id="fn-net-lwip_port-netif_avatar.c-38"></a>

### `avatar_netif_init`

```c
err_t avatar_netif_init(struct netif *netif)
```

> 自动摘要（来自 `docs/api/auto_summaries.json`，不是源码中的人工注释）

从默认网卡取 MAC，设置 netif 名称、ARP 输出、链路输出、硬件地址、MTU 与标志。

**位置**：`net/lwip_port/netif_avatar.c:38`

<a id="fn-net-lwip_port-netif_avatar.c-57"></a>

### `avatar_lwip_poll_rx`

```c
void avatar_lwip_poll_rx(struct netif *netif)
```

> 自动摘要（来自 `docs/api/auto_summaries.json`，不是源码中的人工注释）

无 pending 时每 16 次兜底查一次，循环按最大帧长分配 pbuf 让驱动直收，收窄长度后交给 netif input。

<details>
<summary>函数内备注（4 条）</summary>

**第 62 行**

> ── 空轮询快速路径 ──────────────────────────────────────────────────

> 收包中断是可靠的&quot;有新帧了&quot;信号(驱动在 ISR 里 netdev_rx_wakeup())。
> 没有该信号时整段跳过, 连描述符都不碰 —— 描述符的 cache invalidate
> 每次带两次 fence, 而 net-poll 空闲时每秒空转约 10 万次, 那是 ~9% 的
> CPU, 在 CPU 份额紧张时这 9% 直接决定丢不丢包。

> 每 16 次兜底真查一遍：万一中断丢了(或驱动没有中断通知机制)也不会
> 永久停摆, 最坏是空载时多花 ~0.6% 的 CPU。

**第 78 行**

> 先按最大帧长分配 pbuf, 再让驱动把帧直接写进它的 payload ——
> 这样全路径只剩一次 1400 字节的拷贝(此前是&quot;驱动→栈上 frame→pbuf&quot;
> 两次, 实测共占每帧开销的 62%)。

> 按 PBUF_POOL_BUFSIZE(1536) 分配, pool 本来就不管请求长度, 总是给
> 一整块, 所以按最大帧长要并不会更贵。收到后 pbuf_realloc 收窄到实际
> 长度(单缓冲 pbuf 只是改 len/tot_len, 不搬数据)。

**第 90 行（行尾）**

> 池满, 下一轮再试

**第 102 行**

> 与 netdev.c 的 rx 日志同一级别 + 同一模块位：同一个包可能被两层
> 各记一次(recv_into 缺失时 netdev 会走自己的 recv)。

</details>

**位置**：`net/lwip_port/netif_avatar.c:57`

<a id="mod-net-lwip_port-sys_arch.c"></a>

## net/lwip_port/sys_arch.c

`net/lwip_port/sys_arch.c` · 1 个函数 · 1 个有说明 · 14 行

<a id="fn-net-lwip_port-sys_arch.c-11"></a>

### `sys_now`

```c
u32_t sys_now(void)
```

> 自动摘要（来自 `docs/api/auto_summaries.json`，不是源码中的人工注释）

返回基于系统运行时间的毫秒计数，供 lwIP 使用。

**位置**：`net/lwip_port/sys_arch.c:11`

<a id="mod-net-net.c"></a>

## net/net.c — lwIP 核心锁。net_init() 里初始化；net_poll_once() 和 ksocket 的每次

`net/net.c` · 5 个函数 · 3 个有说明 · 178 行

lwIP 调用都在它里面。可重入（mutex 自带 owner+count），因此
net_poll_once() 内部的 lwIP 回调再进 ksock_* 不会自死锁。

注意：这是睡眠锁，持锁时不能 task_block() —— ksocket 在等待
recv/send 条件时先 net_core_unlock()，睡醒后再 lock。

<a id="fn-net-net.c-40"></a>

### `net_core_lock`

```c
void net_core_lock(void)
```

> ⚠️ 尚无文档注释。请按 [注释规范](README.md) 在函数上方补充。

**位置**：`net/net.c:40`

<a id="fn-net-net.c-46"></a>

### `net_core_unlock`

```c
void net_core_unlock(void)
```

> ⚠️ 尚无文档注释。请按 [注释规范](README.md) 在函数上方补充。

**位置**：`net/net.c:46`

<a id="fn-net-net.c-52"></a>

### `net_init`

```c
void net_init(void)
```

> 自动摘要（来自 `docs/api/auto_summaries.json`，不是源码中的人工注释）

初始化 lwIP、添加并启用 av 网卡、设置静态地址，再启动 DHCP、echo、带宽测试与 HTTP 服务。

<details>
<summary>函数内备注（3 条）</summary>

**第 59 行**

> 必须在任何 ksock / net_poll 调用之前；此时调度器已由 task_init() 拉起。

**第 65 行（行尾）**

> QEMU user-net 的宿主/网关

**第 80 行**

> 收包中断不唤醒任何任务(原因见下面&quot;收包唤醒链路(暂缓)&quot;)：
> 驱动在 ISR 里只调 netdev_rx_wakeup() 置一个&quot;有新帧&quot;的标志, net-poll
> 用 netdev_rx_pending() 读它来挡掉空轮询。net-poll 本身走协作式让出,
> 始终在就绪队列里, 不存在&quot;需要被唤醒&quot;这回事。

> 等异常返回路径能支持&quot;任务上下文里阻塞, 由中断唤醒&quot;之后, 再在这里挂
> 真正唤醒 net-poll 的钩子。

</details>

**位置**：`net/net.c:52`

<a id="fn-net-net.c-101"></a>

### `net_poll_once`

```c
void net_poll_once(void)
```

> 自动摘要（来自 `docs/api/auto_summaries.json`，不是源码中的人工注释）

网络就绪时轮询网卡收包、lwIP 超时处理与带宽统计。

**位置**：`net/net.c:101`

<a id="fn-net-net.c-146"></a>

### `net_poll_task`

```c
void net_poll_task(void *arg)
```

目标形态是：net-poll 空闲时 task_block() 阻塞, 由收包中断唤醒。这样它在
没有流量时不烧 CPU, 也就不会在 g++ 编译这类 CPU 饱和场景下跟别的任务抢
时间片, 进而让 RX 环溢出丢包。

这条路目前走不通, 已退回协作式让出(见 net_poll_task)。
原因在内核的异常返回路径, 不在网络层：

boot/riscv64/exception.S 在 sched_check_and_yield_from_trap() 返回后,
仍然假定 sp 指向进入 trap 时构造的那个帧：

call sched_check_and_yield_from_trap   ← 这里可能已经切换了任务
ld   t0, 32*8(sp) / csrw sepc, t0
ld   t0, 35*8(sp) / csrw sstatus, t0   ← 仍按旧假设从栈上读

被中断抢占的任务满足这个假设(它的 sp 本就是自己 trap frame 的基址),
所以一直没暴露。但在任务上下文里通过 task_block() 睡下的任务不满足 ——
它的 sp 指向内核栈中间的 sched_schedule 调用帧, 那里没有 trap frame。
被唤醒切过去时会从栈上读到垃圾并写进 sstatus, 结果中断从此不再投递。

实测(SG2002, LOG=none)：改成阻塞之后, tick 回调打在 10/20/30/40ms 后
再无输出(定时器停摆), 串口失去响应, ping 不通；而 net-poll 的循环计数
停在它阻塞的那一刻 —— 任务被解阻塞了, 但再没被调度起来。把阻塞改回
task_yield() 后全部恢复：收包 95 Mbps, 零丢包。

要支持这个模式, 得先让异常返回路径在调度切换之后重新取得当前任务的帧指针
(例如把 frame 指针存进 per-CPU 变量, 由调度器在切换时更新)。
在那之前, netdev 层的 netdev_rx_wakeup()(驱动 ISR 调用)只置标志, 不唤醒
任何任务：net-poll 靠 netdev_rx_pending() 读这个标志来省掉空轮询。

<details>
<summary>函数内备注（1 条）</summary>

**第 160 行**

> 回到协作式让出。

> 注意： 不能改成 task_block() 阻塞 + 由中断唤醒：本内核的异常返回路径
> (boot/riscv64/exception.S)在 sched_check_and_yield_from_trap()
> 返回后仍然假定 sp 指向本次 trap 的帧：
> call sched_check_and_yield_from_trap   ← 这里可能已切换任务
> ld t0, 35*8(sp) / csrw sstatus, t0     ← 按旧假设从栈上读
> 被抢占的任务满足这个假设(它的 sp 本就是自己的 trap frame),
> 但在任务上下文里通过 task_block() 睡下的任务, sp 指向内核栈中间的
> sched_schedule 调用帧 —— 被唤醒切过去时会从那里读到垃圾并写进
> sstatus, 结果中断从此不再投递(实测：定时器几毫秒内停摆)。

> 要支持&quot;中断唤醒阻塞任务&quot;, 得先让异常返回路径在切换后重新取得正确
> 的帧指针。在那之前, net-poll 只能继续协程式让出。

</details>

**位置**：`net/net.c:146`

<a id="mod-net-netdev.c"></a>

## net/netdev.c — 收包通知状态。只在启动阶段写一次(irq_backed), 运行期读；

`net/netdev.c` · 8 个函数 · 8 个有说明 · 113 行

pending 由 ISR 置位, 轮询方读取并清除。

<a id="fn-net-netdev.c-21"></a>

### `netdev_rx_set_irq_backed`

```c
void netdev_rx_set_irq_backed(void)
```

> 自动摘要（来自 `docs/api/auto_summaries.json`，不是源码中的人工注释）

标记当前网卡收包有中断通知，使轮询可依赖 pending 标志跳过空转。

**位置**：`net/netdev.c:21`

<a id="fn-net-netdev.c-27"></a>

### `netdev_rx_wakeup`

```c
void netdev_rx_wakeup(void)
```

中断上下文：只置一个标志

**位置**：`net/netdev.c:27`

<a id="fn-net-netdev.c-32"></a>

### `netdev_rx_pending`

```c
bool netdev_rx_pending(void)
```

> 自动摘要（来自 `docs/api/auto_summaries.json`，不是源码中的人工注释）

无中断通知时恒返回 true；有通知时读取并清除 pending 标志后返回是否有新帧。

<details>
<summary>函数内备注（1 条）</summary>

**第 34 行**

> 没有中断通知机制的驱动：老实报告&quot;可能有帧&quot;, 轮询方每次都查

</details>

**位置**：`net/netdev.c:32`

<a id="fn-net-netdev.c-45"></a>

### `netdev_register`

```c
int netdev_register(netdev_t *dev)
```

> 自动摘要（来自 `docs/api/auto_summaries.json`，不是源码中的人工注释）

校验设备包含 send 与 recv 后设为默认网卡并打印名称与 MAC，非法设备返回 -1。

**位置**：`net/netdev.c:45`

<a id="fn-net-netdev.c-58"></a>

### `netdev_send`

```c
int netdev_send(const uint8_t *frame, size_t len)
```

> 自动摘要（来自 `docs/api/auto_summaries.json`，不是源码中的人工注释）

参数合法时把帧交给默认网卡的 send 回调发送，否则返回 -1。

**位置**：`net/netdev.c:58`

<a id="fn-net-netdev.c-66"></a>

### `netdev_recv`

```c
int netdev_recv(uint8_t *frame, size_t maxlen)
```

> 自动摘要（来自 `docs/api/auto_summaries.json`，不是源码中的人工注释）

调用默认网卡 recv 接收一帧，成功时累计计数并采样打印帧长度与以太类型。

<details>
<summary>函数内备注（1 条）</summary>

**第 76 行**

> 逐包一条：只能 DEBUG + 模块位 + 采样。注意 netdev_recv_into 在驱动
> 没有 recv_into 时会回退到这里, 而 netif_avatar 自己也会打一条 ——
> 所以两处的级别和模块位必须一致, 否则同一个包会被两层重复输出。

</details>

**位置**：`net/netdev.c:66`

<a id="fn-net-netdev.c-91"></a>

### `netdev_recv_into`

```c
int netdev_recv_into(uint8_t *dst, size_t maxlen)
```

同 netdev_recv, 但让驱动直接写进 dst。
驱动没有实现 recv_into 时回退到 recv(此时 driver 会经由内部缓冲再拷一次)。

**位置**：`net/netdev.c:91`

<a id="fn-net-netdev.c-104"></a>

### `netdev_mac`

```c
void netdev_mac(uint8_t mac[6])
```

> 自动摘要（来自 `docs/api/auto_summaries.json`，不是源码中的人工注释）

无默认网卡时把输出 MAC 清零，否则复制其 6 字节 MAC。

**位置**：`net/netdev.c:104`

<a id="mod-net-services-dhcp_server.c"></a>

## net/services/dhcp_server.c

`net/services/dhcp_server.c` · 10 个函数 · 10 个有说明 · 235 行

<a id="fn-net-services-dhcp_server.c-54"></a>

### `put_be32`

```c
static void put_be32(uint8_t *p, uint32_t v)
```

> 自动摘要（来自 `docs/api/auto_summaries.json`，不是源码中的人工注释）

把 32 位值按大端顺序写入 4 字节缓冲。

**位置**：`net/services/dhcp_server.c:54`

<a id="fn-net-services-dhcp_server.c-62"></a>

### `ip4_to_be32`

```c
static uint32_t ip4_to_be32(const ip4_addr_t *ip)
```

> 自动摘要（来自 `docs/api/auto_summaries.json`，不是源码中的人工注释）

把 lwIP 的 ip4 地址按 32 位大端序重新排列返回。

**位置**：`net/services/dhcp_server.c:62`

<a id="fn-net-services-dhcp_server.c-69"></a>

### `put_ip`

```c
static void put_ip(uint8_t *p, const ip4_addr_t *ip)
```

> 自动摘要（来自 `docs/api/auto_summaries.json`，不是源码中的人工注释）

经 ip4_to_be32 把 IP 地址以大端序写入缓冲。

**位置**：`net/services/dhcp_server.c:69`

<a id="fn-net-services-dhcp_server.c-74"></a>

### `add_opt_u8`

```c
static void add_opt_u8(uint8_t *buf, size_t *off, uint8_t opt, uint8_t val)
```

> 自动摘要（来自 `docs/api/auto_summaries.json`，不是源码中的人工注释）

在缓冲偏移处写入一个 1 字节长度的 DHCP 选项并推进偏移。

**位置**：`net/services/dhcp_server.c:74`

<a id="fn-net-services-dhcp_server.c-81"></a>

### `add_opt_ip`

```c
static void add_opt_ip(uint8_t *buf, size_t *off, uint8_t opt, const ip4_addr_t *ip)
```

> 自动摘要（来自 `docs/api/auto_summaries.json`，不是源码中的人工注释）

写入一个长度 4 的 IP 地址 DHCP 选项并推进偏移。

**位置**：`net/services/dhcp_server.c:81`

<a id="fn-net-services-dhcp_server.c-89"></a>

### `add_opt_u32`

```c
static void add_opt_u32(uint8_t *buf, size_t *off, uint8_t opt, uint32_t val)
```

> 自动摘要（来自 `docs/api/auto_summaries.json`，不是源码中的人工注释）

写入一个长度 4 的 32 位大端 DHCP 选项并推进偏移。

**位置**：`net/services/dhcp_server.c:89`

<a id="fn-net-services-dhcp_server.c-97"></a>

### `dhcp_get_msg_type`

```c
static uint8_t dhcp_get_msg_type(const uint8_t *pkt, size_t len)
```

> 自动摘要（来自 `docs/api/auto_summaries.json`，不是源码中的人工注释）

从固定头之后遍历选项，返回单字节消息类型，越界、缺项或长度不符返回 0。

**位置**：`net/services/dhcp_server.c:97`

<a id="fn-net-services-dhcp_server.c-120"></a>

### `dhcp_send_reply`

```c
static void dhcp_send_reply(const uint8_t *req, size_t req_len, uint8_t msg_type)
```

> 自动摘要（来自 `docs/api/auto_summaries.json`，不是源码中的人工注释）

构造 BOOTREPLY 回显事务号与客户端地址、填租约和选项，经 UDP 广播给客户端并打日志。

<details>
<summary>函数内备注（5 条）</summary>

**第 129 行（行尾）**

> xid

**第 130 行（行尾）**

> flags

**第 131 行（行尾）**

> yiaddr

**第 132 行（行尾）**

> siaddr

**第 133 行（行尾）**

> chaddr

</details>

**位置**：`net/services/dhcp_server.c:120`

<a id="fn-net-services-dhcp_server.c-172"></a>

### `dhcp_recv`

```c
static void dhcp_recv(void *arg, struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *addr, u16_t port)
```

> 自动摘要（来自 `docs/api/auto_summaries.json`，不是源码中的人工注释）

拷贝并校验请求头、硬件类型与魔数，DISCOVER 回 OFFER、REQUEST 回 ACK，其余丢弃。

**位置**：`net/services/dhcp_server.c:172`

<a id="fn-net-services-dhcp_server.c-210"></a>

### `dhcp_server_init`

```c
void dhcp_server_init(const ip4_addr_t *server_ip, const ip4_addr_t *netmask, const ip4_addr_t *lease_ip)
```

> 自动摘要（来自 `docs/api/auto_summaries.json`，不是源码中的人工注释）

已初始化则返回，否则保存服务器配置并创建绑定 DHCP 端口的 UDP PCB 注册回调。

**位置**：`net/services/dhcp_server.c:210`
