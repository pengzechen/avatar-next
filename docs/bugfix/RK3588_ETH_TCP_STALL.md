# RK3588 大流量下载在 15~22 MB 处永久停住：lwIP refused_data 死锁

**日期**: 2026-12-07
**影响平台**: rk3588-aarch64（RTL8125），但根因在通用 `ksocket` ↔ lwIP 接口，
任何会丢包/乱序的链路（QEMU、WiFi、其他板卡）在大流量下都可能命中
**严重性**: 高（TCP 大文件下载永久卡死；ping / SSH 这类小流量看起来完全正常）

---

## 一、现象

从宿主本地 HTTP 下载 256 MB 到板子 `/dev/null`，跑到 15.3 MB / 21.8 MB
左右进度条变成 `- stalled -`，之后永不恢复：

```text
null   8% |**                              | 21.8M  - stalled -
```

同时宿主侧 `tcpdump` 能看到：

- 板子发出的最后几个 ACK 的窗口是 **2029**，之后一个 ACK 都没有；
- 宿主按 RTO 指数退避重传同一段（0.2s、0.4s、0.9s、1.7s、3.3s…），
  板子既不 ACK 也不 RST，直到 wget 被 `timeout` 杀掉，板子才补一个 RST；
- 同一时间 ping、SSH 都正常，说明 PHY、DMA 描述符环、net-poll 都还活着。

之前 `DEV_GUIDE.md` 把 20 MB 以上的停顿归因为「host USB NCM 丢包 + lwIP
窗口卡小，要换稳定网卡」。丢包只是**触发条件**，真正让它变成永久停住的是
下面这个 `ksocket` 上限。

## 二、根因

`kernel/linux/net/ksocket.c` 的 TCP 收包回调：

```c
if (sk->recv_count >= KSOCK_RECV_QMAX || sk->recv_bytes + p->tot_len > 60000U)
    return ERR_MEM;
```

这个 60000 原本是为了保证 `recv_head` 这条 pbuf 链的 u16 `tot_len` 不回绕。
但 lwIP 在补乱序空洞时，会把「刚到的段 + 后面连续 ooseq 段」**拼成一条
pbuf 链**交给 recv 回调（`tcp_in.c` 的 `recv_data`），长度可以接近整个接收
窗口 `TCP_WND = 44 * 1460 = 64240`。这条链一旦超过 60000 字节：

1. 回调永远返回 `ERR_MEM`，lwIP 把它存进 `pcb->refused_data`；
2. 之后收到含数据的重传段时，`tcp_in.c` 走

   ```c
   if (pcb->refused_data != NULL) {
     if (tcp_process_refused_data(pcb) ... || (refused_data && tcplen > 0)) {
       if (pcb->rcv_ann_wnd == 0)
         tcp_send_empty_ack(pcb);
       goto aborted;   /* 窗口非 0 时：既不重投递，也不回 ACK */
     }
   }
   ```

   现场 `rcv_ann_wnd = 2029`（非 0），于是重传段被**静默丢弃**；
3. 应用侧队列里没有这条链的数据（它在 `refused_data` 里），`poll()` 一直
   不可读，wget 不会 `read()`，也就永远不会 `tcp_recved()`；
4. 窗口永久停在 `64240 - 62211 = 2029`，主机重传永远没有回应 → 死锁。

现场抓到的 `win 2029` 正好等于 `TCP_WND - 62211`，而 `62211 > 60000`，
和代码里的上限完全对上。这也是为什么之前会看到 `snd_wnd` 总是缩到 2029
左右、却再也涨不回去。

## 三、修复

把上限从写死的 60000 改成 `TCP_WND`。本配置 `64240 < 65535`，链不会回绕：

```c
if (sk->recv_count >= KSOCK_RECV_QMAX || sk->recv_bytes + p->tot_len > TCP_WND)
    return ERR_MEM;
```

合法数据满足「应用队列 + `refused_data` + `ooseq` ≤ `TCP_WND`」，所以不会
误拒；即使因时序暂时拒了一次，应用读走队列后 `tcp_process_refused_data()`
重试时，链本身 ≤ `TCP_WND`，一定装得下，不会再出现「永远装不下」的死锁。

同时加一条编译期约束，防止以后打开 window scaling / 调大 `TCP_WND` 时
u16 链长又静默回绕：

```c
_Static_assert(TCP_WND < 0x10000, "ksock recv queue relies on TCP_WND < 64 KiB");
```

## 四、实机验证（RK3588，宿主 100M USB NCM）

内核用 U-Boot TFTP 下载后 `fatwrite` 回 SD p1，读回 CRC32 校验一致
（`f704c176`）。每次都是 256 MB body：

| 场景 | 耗时 | wget | 抓包 |
|---|---|---|---|
| clean | 22.6 s | rc=0 | 0 重传，min_win 62573，268435456 字节全部交付 |
| +0.1% netem loss | 24.0 s | rc=0 | 13 重传 / 942 dup ACK，min_win 9499 |
| +0.5% netem loss | 28.7 s | rc=0 | 58 重传 / 4654 dup ACK，min_win 5840 |
| +1% netem loss | 37.4 s | rc=0 | 139 重传 / 10445 dup ACK，min_win **2920** |
| +1% loss（最终镜像复测） | 67.9 s | rc=0 | 690 重传 / 9807 dup ACK，min_win **1460** |

1% 丢包时窗口最低到 2920 / 1460，说明在途未消费数据约
`64240 - 1460 = 62780` 字节，已经远超旧的 60000 上限——旧代码在这里会把链
收进 `refused_data` 并死锁，新代码正常重传恢复并跑完。耗时随丢包落点波动
（37~68 s），但都 rc=0、body 完整。

修复前同一块板子、同一条链路在 **21.8 MB / win 2029** 处 60 秒内零进展；
修复后 clean 和 1% 丢包都能完整下完 256 MB。

## 五、附带发现

- 本机 RK3588 的调试串口实际是 **`/dev/ttyUSB1`**（能直接看到 U-Boot 和
  `/ #`）；`/dev/ttyUSB0` 是继电器，写它不会有串口输出。`DEV_GUIDE.md`
  原先写反了。
- 宿主 `enx207bd2d4d4e9` 上的 `192.168.100.1/24` 原来是手工地址，板子
  重启/链路 down-up 之后会被 NetworkManager 清掉；U-Boot TFTP 会报
  `ARP Retry count exceeded`，不是网卡坏。已把该地址加进 `k3-direct`
  profile（`nmcli con mod ... +ipv4.addresses`），重启后不再丢。

## 六、改动文件

- `kernel/linux/net/ksocket.c`：上限 `60000` → `TCP_WND`，加 `_Static_assert`
- `platforms/rk3588-aarch64/DEV_GUIDE.md`：更正 20 MB 停住的结论和串口编号
