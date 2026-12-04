# python -m http.server 卡死 / Ctrl+C 后整机网络停摆

**日期**: 2026-12-04
**影响架构**: aarch64 / riscv64 / x86_64（与架构无关；x86_64 实测）
**严重性**: 高（Ctrl+C 关闭监听 socket 时任务死循环并持有 `net_core_lock`，
guest 的 SSH/HTTP/网络全部停摆）
**触发条件**: guest 里运行 `python3 -m http.server`，然后 Ctrl+C 退出

---

## 一、症状

1. `http.server` 启动后，宿主 `http://127.0.0.1:18000/` 访问不了
   （这一条通常是 QEMU 没配 8000 的 hostfwd，见 §五）。
2. Ctrl+C 后 Python 打印
   `Keyboard interrupt received, exiting.`，但 shell 不回来；
   随后整个 guest 失联：SSH 连不上、HTTP 超时，QEMU 进程占用 ~200% CPU。

## 二、根因（三个独立问题）

### 1. `getfqdn()` 卡在非阻塞 socket 的 `recvmsg` 上

`HTTPServer.server_bind()` 会调用 `socket.getfqdn("0.0.0.0")`；Python 把它换成
主机名（`avatar`）再做反向解析。slirp DNS 对单标签名返回 **SERVFAIL**，
musl 的解析器用的是 `SOCK_NONBLOCK` 的 UDP socket，收到 SERVFAIL 后重发并
再次 `recvmsg`，期望 `EAGAIN`。

但 ksocket 的 syscall 路径（`sendto/recvfrom/sendmsg/recvmsg`）只检查 syscall
的 flags，**没有把 fd 的 `O_NONBLOCK` 转成 `KSOCK_MSG_DONTWAIT`**（`read/write`
路径有）。于是 `recvmsg` 在 `ksock_recvfrom` 里睡死，`getaddrinfo()` 永不返回，
`http.server` 在打印 `Serving HTTP` 之前卡住。

修复：`kernel/linux/net/sock_syscall.c` 新增 `sock_nonblock_flag()`，四个
socket syscall 都 `flags |= sock_nonblock_flag(current, fd)`。

### 2. `/etc/hosts` 没有 localhost / 主机名

即使不睡死，`getfqdn("avatar")` 也要走一次约 5s 的 DNS 超时（而且
`poll` 是轮询等待，期间 CPU 空转）。rootfs 现在生成：

```
127.0.0.1 localhost avatar
```

修复后 `getfqdn("0.0.0.0")` 从 5s 降到 0.08s。
见 `tools/make_rootfs.sh`。

### 3. `close()` 监听 socket 触发 lwIP 断言死循环（真正导致整机停摆）

`python -m http.server` 退出时 `server_close()` 会 `close()` 监听 fd。
`ksock_close()` 对所有 TCP pcb 都执行：

```c
tcp_recv(pcb, NULL);
tcp_err(pcb, NULL);
tcp_sent(pcb, NULL);
```

而 lwIP 这三个函数都有：

```c
LWIP_ASSERT("invalid socket state ...", pcb->state != LISTEN);
```

`net/lwip_port/arch/cc.h` 里：

```c
#define LWIP_PLATFORM_ASSERT(x) do { } while (1)
```

于是监听 pcb 上直接进入 `while(1)`，而且是在 **持有 `net_core_lock`** 的
`ksock_close()` 里 —— net-poll、所有 socket syscall 都被锁死，整机网络停摆。
QEMU 里 4 个 vCPU 有两个在自旋（一个 `tcp_recv`、一个 UART 轮询），
宿主看到 ~200% CPU。

GDB 抓到的现场（`-s -gdb tcp::12345`）：

```
Thread 4 (CPU#3 [running]):
#0 tcp_recv (pcb=...TCP_PCB_LISTEN_base...) at net/lwip/src/core/tcp.c:2024
#1 ksock_close (si=<optimized out>) at kernel/linux/net/ksocket.c
```

修复：`ksock_close()` 先判断 `pcb->state == LISTEN`：

- LISTEN：只 `tcp_arg(NULL)` + `tcp_accept(NULL)` + `tcp_close()`；
- 其它状态：正常清 `recv/err/sent` 回调再关闭。

### 4. 退出后端口仍被 TIME_WAIT 占用（重启报 EADDRINUSE）

`http.server` 每处理一个请求都会建立一条 TCP 连接；连接关闭后 lwIP 会留下
TIME_WAIT pcb。`tcp_bind()` 只有在**新旧 pcb 都设置 SOF_REUSEADDR** 时才跳过
端口冲突检查。

但这里有两层缺失：

1. `lwipopts.h` 没有定义 `SO_REUSE`，lwIP 默认是 **0**，整套 REUSEADDR 逻辑
   被编译掉；
2. `ksock_setsockopt()` 对 `SO_REUSEADDR` 直接返回 0，从未调用
   `ip_set_option(pcb, SOF_REUSEADDR)`。

于是 Ctrl+C 退出后立刻重启 `python -m http.server` 就报
`OSError: [Errno 98] Address in use`。修复：

- `net/lwip_port/lwipopts.h` 增加 `#define SO_REUSE 1`；
- `kernel/linux/net/ksocket.c` 的 `setsockopt` 真正把 `SO_REUSEADDR` 落到
  TCP/UDP pcb 的 `SOF_REUSEADDR` 上。

验证：起 server → 3 次 GET → Ctrl+C → 立刻再起 server → 正常
`Serving HTTP`（不再 EADDRINUSE）。

## 三、验证

全新 rootfs + 新内核（x86_64 + KVM，QEMU 带 8000 hostfwd）：

```
~ # cd /tmp && echo HELLO_HTTP > index.html && python3 -m http.server 8000
Serving HTTP on 0.0.0.0 port 8000 (http://0.0.0.0:8000/) ...

$ curl http://127.0.0.1:18002/index.html
HELLO_HTTP

（guest 里 Ctrl+C）
Keyboard interrupt received, exiting.
/tmp # echo AFTER_HTTP
AFTER_HTTP
```

Ctrl+C 后 prompt 正常返回，SSH/HTTP 仍然可用，guest 不再失联。
三架构编译通过。

## 四、为什么以前没暴露

- 内核自带 HTTP server 和 tcp_echo 只在启动时 bind/listen，从不关闭监听 fd；
- nginx 也是常驻进程，退出路径很少被踩到；
- ping/UDP 没有 LISTEN pcb；
- `LWIP_PLATFORM_ASSERT` 被定义成静默 `while(1)`，不打印任何东西，现场只剩
  “卡住 + 200% CPU”，非常难定位。

后续可以考虑把 `LWIP_PLATFORM_ASSERT` 改成 `KLOG_ERROR + platform_panic()`，
让这类 lwIP 断言以 panic 形式暴露，而不是静默死循环。

## 五、宿主访问：hostfwd

默认 `run-net` 现在带两个转发：22 → `NET_SSH_PORT`，8000 → `NET_HTTP_PORT`
（x86_64 是 18000，aarch64 18001，riscv64 18002）。guest 里
`python3 -m http.server 8000`，宿主访问 `http://127.0.0.1:18000/`。

如果自己覆盖 `QEMU_NET_FLAGS`，别忘了把 8000 的 hostfwd 也带上，例如：

```bash
make PLATFORM=qemu-virt-x86_64 PYTHON_DEV=1 run-net \
  QEMU_NET_FLAGS='-netdev user,id=net0,net=192.168.7.0/24,host=192.168.7.2,hostfwd=tcp:127.0.0.1:2224-192.168.7.1:22,hostfwd=tcp:127.0.0.1:18000-192.168.7.1:8000 -device virtio-net-device,netdev=net0,mac=52:54:00:12:34:56'
```

## 六、涉及文件

- `kernel/linux/net/ksocket.c` — LISTEN pcb 的 close 分支；SO_REUSEADDR
- `kernel/linux/net/sock_syscall.c` — `O_NONBLOCK` → `KSOCK_MSG_DONTWAIT`
- `net/lwip_port/lwipopts.h` — `SO_REUSE 1`
- `tools/make_rootfs.sh` — `/etc/hosts` 的 localhost/avatar 条目
- `net/lwip_port/arch/cc.h` — 断言目前仍是静默 `while(1)`（未改）
