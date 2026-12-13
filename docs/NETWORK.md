# 网络与 SSH（QEMU 三架构）

本文记录 Avatar OS 当前的网络模型，以及如何从开发机通过 dropbear 登录三个
QEMU 平台（aarch64 / riscv64 / x86_64）。

## 1. 内核侧现状

- 协议栈：lwIP（`net/lwip`），网卡驱动 `driver/eth/virtio_net.c`
  （virtio-mmio）。
- 每架构 MMIO 基址在 `platforms/*/platform.conf` 的 `eth.base`：
  - aarch64: `0x0a003e00`
  - riscv64: `0x10008000`
  - x86_64:  `0xfeb02e00`（`-machine microvm`）
- 静态 IPv4（`net/net.c`）：
  ```
  addr=192.168.7.1/24   gw=192.168.7.2（QEMU user-net 宿主）   MAC=52:54:00:12:34:56
  ```
- 回环接口 `lo`：`127.0.0.1/8`，由 lwIP 的 `LWIP_HAVE_LOOPIF` 提供
  （`net/lwip_port/lwipopts.h`）。**NO_SYS=1 下必须由应用主循环调
  `netif_poll_all()` 排空 lo 的发送队列** —— `net/net.c` 的
  `net_poll_once()` 已经调了；漏掉时 127.0.0.1 的 connect 会一直重传。
- 内核内建服务：
  | 端口 | 服务 | 备注 |
  |---|---|---|
  | 22/tcp | dropbear | rootfs 的 `/etc/rcS` 启动 |
  | 80/tcp | lwIP HTTP server | `NGINX_TEST=1` 时关闭，让 nginx 用 |
  | 67/udp | DHCP server | 给 **VMM 下游 guest** 发 192.168.7.2 |
  | 1234/tcp | TCP echo | |
  | 1235/udp | bwtest sink | |

注意：Avatar 的 DHCP server 是给「跑在 Avatar 里的 guest Linux」用的；Avatar
自己对 QEMU 主机侧是**静态 IP**，不跑 DHCP client。

lwIP 是 `NO_SYS=1` 构建，raw API 不是线程安全的。内核用
`include/net/net.h` 的 `net_core_lock()` 把 `net-poll` 任务和 ksocket 的
每次 lwIP 调用串起来；ksocket 等待 recv/send 条件时会先放锁再睡。细节和
SMP=4 下修过的几个丢唤醒/丢 SIGCHLD 问题见
[`docs/bugfix/SMP_SSH_LWIP_RACES.md`](bugfix/SMP_SSH_LWIP_RACES.md)。

### ip 命令（2026-12）

rootfs 里的 `/bin/ip` 是 **busybox 自带的 `ip` applet**（不是自造工具）。
内核实现了只读的 rtnetlink（`AF_NETLINK` + `NETLINK_ROUTE`）：

- `RTM_GETLINK` → `RTM_NEWLINK`（ifname/MAC/MTU/flags/operstate）
- `RTM_GETADDR` → `RTM_NEWADDR`（IPv4 地址/前缀/广播/永久标志）
- `RTM_GETROUTE` → `RTM_NEWROUTE`（default + 直连路由）
- 每个 dump 以 `NLM_F_MULTI` + `NLMSG_DONE` 结束

支持：

```bash
ip addr
ip link
ip route
ip neigh        # 空表（没有导出 lwIP ARP 表）
```

**可写部分**：只支持切换 default route（用于在 `av0` / `wl0` 之间选默认
通路）。busybox `ip` 的 `dev wl0` 依赖 `if_nametoindex()` /
`SIOCGIFINDEX`，内核还没实现，所以要用 `via X`，由内核按网关所在
子网自动选网卡：

```bash
ip route replace default via 192.168.1.1    # 走 WiFi（wl0）
ip route replace default via 192.168.100.1  # 走有线（av0）
```

`ip addr add/del`、`ip link set`、非 default 的 `ip route add` 仍然
`Operation not supported`；地址本身还是 `net_init()` / DHCP 配。

`ip addr` 会同时 dump `lo`、`av0`、`wl0`（顺序与 Linux 一致，lo 是 1）：

```text
1: lo: <LOOPBACK,UP> mtu 65536 state UP qlen 1000
    link/loopback
    inet 127.0.0.1/8 scope host lo
2: av0: <BROADCAST,MULTICAST,UP,LOWER_UP> mtu 1500 state UP qlen 1000
    link/ether c0:74:2b:fa:92:04
    inet 192.168.100.2/24 brd 192.168.100.255 scope global av0
3: wl0: <BROADCAST,MULTICAST,UP,LOWER_UP> mtu 1500 state UP qlen 1000
    link/ether d0:39:57:60:e4:b1
    inet 192.168.1.200/24 brd 192.168.1.255 scope global wl0
```

`ip route` 默认仍然是有线优先：

```text
default via 192.168.100.1 dev av0  src 192.168.100.2
192.168.100.0/24 dev av0 scope link  src 192.168.100.2
192.168.1.0/24 dev wl0 scope link  src 192.168.1.200
127.0.0.0/8 dev lo scope host
```

所以 **默认 `ping baidu` 走 eth（av0）**。如果有线侧没有 NAT/外网，
它会 100% 丢包；执行 `ip route replace default via 192.168.1.1` 后
default 变成 wl0，`ping baidu` 才走 WiFi（实测 2/2，50–290 ms）。

### ifconfig（传统 socket ioctl，2026-12）

rootfs 里的 `/bin/ifconfig` 也是 busybox applet。它和 `ip` **不是同一条路**：
`ip` 走 rtnetlink，`ifconfig` 走 1990 年代那套 `AF_INET` socket ioctl
（实现在 `kernel/linux/net/ifioctl.c`）：

```text
socket(AF_INET, SOCK_DGRAM)
  → SIOCGIFCONF      枚举 lo / av0 / wl0
  → SIOCGIFFLAGS / SIOCGIFADDR / SIOCGIFNETMASK / SIOCGIFBRDADDR /
    SIOCGIFHWADDR / SIOCGIFMTU / SIOCGIFTXQLEN / SIOCGIFINDEX
```

数据源和 rtnetlink 相同（`net_get_loop_info` / `net_get_info` /
`net_get_wifi_info`），所以 `ifconfig` 和 `ip addr` 不会给出两套说法。
`/proc/net/dev` 也补上了（v2 格式），否则 busybox 每次都会先打一行
"can't open /proc/net/dev"。

收发计数器是**真实值**，统一走 lwIP 的 per-netif MIB2 计数：

- `lo`：lwIP 在 `netif_loop_output` / `netif_poll` 里自己维护；
- `av0`：`netif_avatar.c` 在 `avatar_linkoutput`（TX）和收包 poll（RX）里补；
- 只开了 `MIB2_STATS`，其它 `LINK_STATS`/`IP_STATS` 等全局统计显式关闭
  （`net/lwip_port/lwipopts.h`），热路径上只有一次 per-netif 自增。

所以 `ping` 之后 `ifconfig` 的 `RX/TX packets/bytes` 会跟着涨，
`ping 127.0.0.1` 涨的是 `lo`。计数器是 u32（和 lwIP 一致），4G 回绕。

```bash
ifconfig            # lo + av0 全量信息（地址/掩码/广播/MAC/MTU/flags）
ifconfig av0        # 单张卡
```

**只读**：`ifconfig av0 10.0.0.1`、`ifconfig av0 up` 需要 `SIOCSIFADDR` /
`SIOCSIFFLAGS` 这些写方向 ioctl，返回 `Operation not supported`（不会假装
成功）。改地址/默认路由仍走 rtnetlink（`ip route replace default via ...`）。
顺带：`SIOCGIFINDEX` 现在有了，busybox `ip` 的 `dev <name>` 依赖的
`if_nametoindex()` 不再是缺口。

### 回环接口 lo（2026-12）

`lo` 的用途是让同一台 Avatar 上的进程互相通信，不再被迫绕 QEMU 宿主：

- 服务监听 `0.0.0.0:PORT`（nginx 的 `listen 80`）或 `127.0.0.1:PORT`
  都能被本机客户端连上；
- 127.0.0.1 的 TCP 包走 lwIP 的 loopif，**不出 virtio-net 队列**，
  因此不依赖 QEMU user-net / 宿主防火墙；
- `SO_REUSEADDR`、`accept4(O_NONBLOCK)` 等原有 socket 语义不变。

验证（guest 内）：

```sh
ip addr                     # 能看到 lo 和 av0
ip route                    # 127.0.0.0/8 dev lo scope host
# 用 busybox 的 nc 起一个服务，再从回环地址连过去：
nc -l -p 18080 &
echo hello | nc 127.0.0.1 18080
```

C 程序里可以按常规写法使用：

```c
int fd = socket(AF_INET, SOCK_STREAM, 0);
struct sockaddr_in sa = { .sin_family = AF_INET, .sin_port = htons(8080),
                          .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
bind(fd, (struct sockaddr *)&sa, sizeof(sa));
```

本次改动验证覆盖了 `bind(0.0.0.0)` + `connect(127.0.0.1)` 和
`bind(127.0.0.1)` 两种形态（SMP=1 与 SMP=4 各跑一遍），以及 eventfd
阻塞唤醒、socketpair 的 stream/dgram、sendmsg/recvmsg、shutdown/EPIPE、
200 KiB 阻塞收发。


内核实现见 `kernel/linux/net/netlink.c`；`ifconfig` / `route` 仍然依赖
`SIOCGIF*` / `/proc/net/dev`，未实现。

### DNS 与 ping（2026-12）

- **DNS**：rootfs 的 `/etc/resolv.conf` 由 `tools/make_rootfs.sh` 生成，
  默认 `nameserver 192.168.7.3`。这是 QEMU user-net 的虚拟 DNS 地址
  （网段第 3 个地址），**不是**网关 `.2`。换网段时用
  `make ... rootfs DNS_SERVER=<addr>` 覆盖。
- 用户态解析走 musl 的 `getaddrinfo()` → `/etc/resolv.conf`，依赖内核的
  `sendmsg/recvmsg`（2026-12 已实现）。`busybox nslookup baidu.com` 和
  `ping baidu.com` 都能拿到地址。
- **ping**：busybox 用 `socket(AF_INET, SOCK_RAW, IPPROTO_ICMP)`。内核
  `ksocket` 用 lwIP raw API 实现：只放行 ICMP；收到的 packet 里
  **echo request 仍交回 lwIP**（所以别人 ping 内核照常回），只把 echo reply
  交给 socket。`recvfrom` 返回 **IP 头 + ICMP**，与 Linux raw socket 语义一致。
  阻塞的 `recvfrom` 会被 **SIGINT/SIGALRM 打断成 EINTR**（`task_send_signal`
  唤醒 TASK_BLOCKED；socket 等待点返回 `-EINTR`），所以 Ctrl+C 能停、busybox
  ping 每秒发下一包的 SIGALRM 也能生效。
- ⚠️ **外部地址能不能 ping 通还取决于宿主**。QEMU user-net（slirp）转发
  ICMP echo 需要宿主允许非特权 ping socket（sysctl
  `net.ipv4.ping_group_range` 覆盖 QEMU 进程的 gid），或者 QEMU 有
  `CAP_NET_RAW`。否则 `ping 192.168.7.2`/`192.168.7.3`（slirp 自己的虚拟
  地址）能回，ping 外网会超时 —— 这不是内核的问题。验证方法：

  ```bash
  cat /proc/sys/net/ipv4/ping_group_range   # 例如 "1 0" 表示禁用
  sudo sysctl -w net.ipv4.ping_group_range="0 2147483647"
  ```

## 2. QEMU 主机侧：默认 user-net（slirp）

`mk/toolchain.mk` 的默认 `QEMU_NET_FLAGS`：

```
-netdev user,id=net0,net=192.168.7.0/24,host=192.168.7.2,\
hostfwd=tcp:127.0.0.1:$(NET_SSH_PORT)-192.168.7.1:22,\
hostfwd=tcp:127.0.0.1:$(NET_HTTP_PORT)-192.168.7.1:8000
-device virtio-net-device,netdev=net0,mac=52:54:00:12:34:56
```

- `NET_SSH_PORT`：aarch64 2222 / riscv64 2223 / x86_64 2224；
- `NET_HTTP_PORT`：aarch64 18001 / riscv64 18002 / x86_64 18000。
  它把 guest 的 8000 转到宿主，`python3 -m http.server 8000` 后直接访问
  `http://127.0.0.1:18000/`（x86_64）。可用 `NET_HTTP_PORT=` 覆盖。

- slirp 的虚拟网段与 Avatar 同为 `192.168.7.0/24`，宿主是 `192.168.7.2`；
- `hostfwd` 的 guest 地址必须**显式**写 `192.168.7.1`。写成 `-:22` 会落到
  slirp 自己 DHCP 分配的地址（.15），Avatar 不认这个地址，症状是
  「`nc 127.0.0.1:PORT` 通、SSH 一握手就断」。
- 三架构默认端口（`mk/config.mk` 的 `NET_SSH_PORT`，可命令行覆盖）：
  - aarch64: **2222**
  - riscv64: **2223**
  - x86_64:  **2224**

## 3. SSH 登录

```bash
# 1) 构建（内核 + rootfs；rootfs 里会装 dropbear 与 /etc/rcS）
make PLATFORM=qemu-virt-aarch64 kernel rootfs

# 2) 启动（默认 user-net，自动打印 SSH 提示）
make PLATFORM=qemu-virt-aarch64 run-net

# 3) 开发机上
ssh -p 2222 root@127.0.0.1
```

- host key 在 **rootfs 构建时预生成并打进镜像**：
  `apps/dropbear-2024.86/.ssh_hostkey_ed25519`（gitignore 的本地缓存，首次
  `make rootfs` 时用 `dropbearmulti-x86_64 dropbearkey` 生成一次）。因此
  反复 `make rootfs`、反复启动 QEMU，指纹都不变。也可以在构建时显式指定：
  ```bash
  make PLATFORM=qemu-virt-aarch64 rootfs SSH_HOSTKEY=~/.ssh/dropbear_hostkey
  ```
  （用 `dropbearkey -t ed25519 -f ...` 生成；host key 与架构无关。）
- rootfs 的 `/etc/rcS` 在交互 shell 之前执行：
  ```sh
  /usr/sbin/dropbear -R -B -p 22 >>/var/log/dropbear.log 2>&1
  ```
  `-R` 在 host key 已存在时不会重新生成；`-B` 允许空密码。
  dropbear 的日志走 stderr，重定向到 `/var/log/dropbear.log` 后不会再
  冲到串口/交互 shell 上；需要看连接日志时在 guest 里
  `tail -f /var/log/dropbear.log`。
- 空密码只适合「hostfwd 绑在 127.0.0.1」的本地开发场景。需要公钥登录时，
  在构建 rootfs 时注入：
  ```bash
  make PLATFORM=qemu-virt-aarch64 rootfs SSH_AUTHORIZED_KEYS=~/.ssh/id_ed25519.pub
  ```
  （会装到镜像的 `/root/.ssh/authorized_keys`，权限 600。）
- x86_64 的 `run-net` 走 `-machine microvm -enable-kvm -cpu host`；没有 KVM 的
  机器可以手工用 `-machine microvm -cpu max` 启动。

## 4. 可选：tap 直连

不想用 slirp 时（例如需要 ICMP、任意端口、固定 MAC/IP），用 tap：

```bash
sudo ip tuntap add dev tap0 mode tap user "$USER"
sudo ip addr add 192.168.7.2/24 dev tap0
sudo ip link set tap0 up
make PLATFORM=qemu-virt-aarch64 run-net \
  QEMU_NET_FLAGS='-netdev tap,id=net0,ifname=tap0,script=no,downscript=no -device virtio-net-device,netdev=net0,mac=52:54:00:12:34:56'
ssh root@192.168.7.1     # 同一 /24，无需 hostfwd
```

tap 模式下宿主与 Avatar 同网段，`hostfwd` 不需要；但 Avatar 的默认网关是
QEMU/宿主侧的 192.168.7.2，访问其它网段仍需在内核里补默认路由。

## 5. 交互式 SSH（PTY）

`ssh -p 2222 root@127.0.0.1` 现在可以直接进交互式 shell（`~ #`），可以连续
执行命令、`ls`、`sleep` 后继续输出。

之前 PTY 会话认证成功但无输出的根因：dropbear 的 `ptycommand` 把
`channel->bidir_fd` 设成了 0，而 pty master 同时是 readfd 和 writefd。子进程
退出时 `close_chan_fd(writefd, SHUT_WR)` 走了 `m_close()`，把同一个 fd 的读端
也关掉，shell 的输出就丢了。修法是 `channel->bidir_fd = 1`（双向 fd，关闭一半
不销毁）。补丁在 `tools/patches/dropbear-pty-bidir.patch`，重新生成三架构
二进制用：

```bash
tools/build_dropbear.sh aarch64
tools/build_dropbear.sh riscv64
tools/build_dropbear.sh x86_64
```

## 6. 已知限制

- **nginx 三架构可用**（单进程模式）：内核 `NGINX_TEST=1` 会关掉内建
  HTTP server，rootfs 里的 `/bin/nginx` 直接 `listen 80`。构建/运行方式和
  `master_process off` 的原因见 [`docs/app/nginx/readme.md`](app/nginx/readme.md)。
- **SMP=4 的 SSH 已可用**（aarch64/riscv64/x86_64 都验证过连续 5 次
  `ssh root@127.0.0.1 '<cmd>'` + `ssh -tt` 交互式 PTY）。修过的坑和验证
  方法见 [`docs/bugfix/SMP_SSH_LWIP_RACES.md`](bugfix/SMP_SSH_LWIP_RACES.md)。
- **不要用 `nc -z` / 端口扫描式短连接风暴压测 22 端口**：这种“连上立刻
  RST、从不读 banner”的模式在单次 80~200 个突发下仍可能把 lwIP 的
  `tcp_active_pcbs` 写成自环，`tcp_input()` 会一直占着 `net_core_lock`，
  表现为所有网络 syscall 卡死；重启 guest 恢复。正常 SSH 重连（读 banner、
  正常 FIN）不受影响。根因/后续方向见同一篇 bugfix 文档。
- `execveat` 已实现（aarch64/riscv64 是 281，x86_64 是 322）：dropbear 的
  `fexecve()` 现在能真正 re-exec 子进程，启动时不再打印
  `Unknown syscall: 281` / `fexecve failed, disabling re-exec` /
  `Failed to open '/proc/self/fd/4'`。`AT_EMPTY_PATH` 从 fd 的
  `vfs_file->path` 取路径；`/proc/self/fd/N` 链接本身仍未实现（已不需要
  这条 fallback）。
- 不支持硬链接：`link()/linkat()` 返回 `-EPERM`。dropbear 生成 host key 时
  会先写 `.tmp`、再 link 成正式文件；x86 早期这里错误地返回 0，导致 dropbear
  删掉 `.tmp` 后 host key 消失（表现为 `Couldn't read or generate hostkey`）。
  改 syscall 桩时不要把它改回“假成功”。
- `utimensat` 已实现（2026-12）：真正写 ext4 inode 的 atime/mtime/ctime，
  支持 `times == NULL` / `UTIME_NOW` / `UTIME_OMIT` / `futimens`。此前是
  "返回 0 的桩"，`touch` 新文件不创建；后来改成 ENOSYS 又让 setuptools 的
  `egg_info` 失败（`pip install uwsgi`）。改动时两种"假"都不能回退。
- x86 平台必须 `mmio_vma = true`：virtio-net 用物理地址时 boot 恒等映射可用、
  用户进程页表不可用，dropbear 一发包就 `#PF`。
- 历史文档 `docs/app/nginx/readme.md` 里的 `192.168.100.x` 是旧配置，当前是
  `192.168.7.0/24`。
- 三架构同时 `run-net` 时用不同 `NET_SSH_PORT`（默认已错开）；如果手动覆盖
  `QEMU_NET_FLAGS`，端口提示不会打印，需要自己加 hostfwd。

## 附：WiFi（RTL8852BE）

板载 M.2 E-key 的 RTL8852BE 走 `pcie2x1l0`（`pcie@fe170000`），
与有线网卡（`pcie2x1l1` / RTL8125）是两条独立链路。2026-12 已跑到
**M5**：固件下载、MAC/BB/RF、scan/auth/assoc、WPA2-PSK 4-way + CCMP、
wl0 接入 lwIP、DHCP、ping 通 AP 网关。

```bash
make PLATFORM=rk3588-aarch64 LOG=info SMP=8 kernel -j8     # 默认编入探测
make PLATFORM=rk3588-aarch64 WIFI=none kernel -j8          # 关掉
```

预期串口输出：

```
[rtl8852be] visible: 10ec:b852 bus=0x20 bar2=0xf2200000 link=L0 msix=0 msi=1
```

完整路线（固件下载 / RF 校准 / WPA2 / lwIP 接入）、工作量与风险见
[`docs/wifi/RTL8852BE.md`](wifi/RTL8852BE.md)。

网卡名是 `wl0`，DHCP 拿到 AP LAN（192.168.1.0/24）的地址：

```
[net] wl0 up ip=192.168.1.200/255.255.255.0 gw=192.168.1.1
/ # ping -c 2 192.168.1.1     # 0% packet loss
/ # wget -O /tmp/a.html http://192.168.1.1/   # 4468 B, 100%
```

有线 `av0` 仍是默认网卡；访问 AP LAN 以外的地址需要切换默认网卡。
`ip addr` 现在同时显示 `lo`/`av0`/`wl0`；`/proc/wifi` 只保留硬件/MLME
统计，末尾是 `stage: M5 (wl0 up, DHCP)`，地址以 `ip addr` 为准。
