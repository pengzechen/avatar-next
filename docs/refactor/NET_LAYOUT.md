# 网络子系统目录归属建议（`kernel/net` 还是顶层 `net/`）

> 状态：**已实施（2026-12）**。`net/` 已迁到顶层并与 `fs/` 并列；`webcam_httpd` 已删除；
> `NET_DEMO` 开关与 `driver/eth → driver/net` 改名**未做**，见 §9 实施记录。
> 范围：只讨论目录归属与内部分层；具体清理动作（删死代码、加 `NET_DEMO` 开关）见文末。

## 0. 结论

**推荐把网络实现从 `kernel/net/` 迁到顶层 `net/`，与 `fs/` 并列**，形成：

```
fs/     存储子系统（VFS + 后端 + port）
net/    网络子系统（栈 + 后端 + port + 服务）
```

同时保持三段边界不变：

| 层 | 位置 | 职责 |
|---|---|---|
| 硬件 | `driver/net/`（由 `driver/eth/` 改名） | virtio-net / cvitek GMAC，只实现 `netdev_t` |
| 子系统 | `net/` | lwIP、移植层、`netdev` 抽象、内建服务 |
| Linux ABI | `kernel/linux/net/`（不动） | `ksocket`、socket syscall，对应 `kernel/linux/fs/` |

**这不是“照抄 Linux”。** 判断依据全部来自本仓库已有的约定，见 §2；Linux 恰好也把 `net/`
放在顶层，只是巧合。本方案明确**不采用** Linux 的 `net/ipv4`、`net/core`、`net/netfilter`
那套协议族目录——我们只有一套 lwIP，按“上游 / port / 服务 / 演示”分层就够。

如果近期不想动构建，退路是 §3 的方案 C（留在 `kernel/net`，只做内部整理），代价是
永久接受“fs 在顶层、net 在 kernel 下”的不对称。

---

## 1. 现状地图：网络代码其实分在四个地方

```
kernel/net/                     ← 网络实现（1,844 行自有代码）
├── net.c / netdev.c            栈入口、核心锁、poll 任务、网卡抽象
├── lwip/                       上游 lwIP（313 文件 / 5.1 MB / 123 个 .c，只编 26 个）
├── lwip_port/                  移植层（netif_avatar / sys_arch / lwipopts / cc.h）
├── dhcp_server.c               给 VMM 下游 guest 发地址（真服务）
├── http_server.c               内核演示首页，80/tcp
├── tcp_echo.c                  手工 echo 测试，1234/tcp
├── bwtest.c                    手工 UDP 打流测试，1235/udp
└── webcam_httpd.c              摄像头页面（无调用点，死代码）

kernel/linux/net/               ← Linux ABI 层（1,423 行）
├── ksocket.c                   lwIP raw API 之上的阻塞 socket 语义 + fd 集成
└── sock_syscall.c              socket/bind/listen/accept/... 的 syscall 入口

driver/eth/                     ← 网卡驱动（硬件）
├── virtio_net.c / cvitek_eth.c 实现 netdev_t，probe 时 netdev_register()
└── bwtest.ps1 / send.py        手工测试脚本（位置不对，见 §6）

driver/net/                     ← 只有一个 20 行的 drivers.mk，没有驱动源码
include/net/                    ← 公共头：net.h（栈 API）、netdev.h（网卡抽象）
```

一句话：**“网络”不是一个目录，是四层。** 现在只有“子系统实现”这一层被塞进了
`kernel/`，另外三层各自在合理位置。用户感觉“乱”，本质是**层次没在目录上体现**，
而不是 net 放错了大方向。

体量参考（自有代码，不含 lwIP）：

| 目录 | 行数 |
|---|---|
| `fs/vfs` + `fs/pseudofs` | ≈ 5.1k |
| `kernel/vmm` | ≈ 13.8k |
| `kernel/linux`（ABI personality） | ≈ 13.7k |
| `kernel/net` + `lwip_port` | ≈ 1.8k |

x86_64 实测：自有 net 对象 22 KB text；其中**演示/测试四个文件占 12.4 KB**；
lwIP 另占 71 KB text + **926 KB BSS**（`MEM_SIZE` 512K + pbuf 池 384K）。

---

## 2. 判断标准：从本仓库自己提炼，而不是从 Linux

本仓库对“kernel 内 / kernel 外”其实已经有一套隐含规则，只是没人写下来：

| 维度 | `kernel/mm task rt time debug vmm` | `fs/` | `kernel/net`（现状） |
|---|---|---|---|
| 有无上游代码 + 移植层 | 无 | 有（lwext4 / FatFs + `port/`） | **有（lwIP + `lwip_port/`）** |
| 是否有对应的 ABI 胶水 | 无 | 有（`kernel/linux/fs`） | **有（`kernel/linux/net`）** |
| 是否可裁剪 | 部分 | 是（`AVATAR_HAS_FILESYSTEM`） | 是（`ETH=none`） |
| 与硬件的边界 | 无 / 内建 | `driver/blk`、`driver/storage` | `driver/eth` |
| `include/` 是否已有对称节点 | `include/{mm,task,rt,vmm}` | `include/fs` | **`include/net`** |

按这张表，`net` 的形状和 `fs` 完全一致，和 `mm/task/rt/vmm` 完全不一致。
所以规则可以写成：

> **kernel/**：与 CPU/内存/调度/虚拟化强耦合、没有上游代码的核心机制。
> **fs/、net/**：自带上游栈 + port 层、通过 ABI 暴露、可裁剪的子系统。
> **driver/**：硬件。**kernel/linux/**：ABI 胶水，只做语义转译。

这条规则下，`kernel/net` 是唯一的例外——**不是因为它错了，而是因为它是
`fs/` 收编之前的历史形态**。`fs/` 已经走过同一条路（lwext4 从 `third_party/`
收编到 `fs/ext4/lwext4`），`net/` 只是还没跟上。

---

## 3. 三个方案

### 方案 A：留在 `kernel/net`（现状）

- 优点：零改动；`kernel/` 下确实都是“内核态代码”。
- 缺点：与 `fs/` 不对称；`kernel/` 同时容纳核心机制（mm/task/rt/vmm）和
  ABI personality（linux）和一个带上游代码的子系统（net），目录失去判别力；
  `kernel/linux/net` 与 `kernel/net` 的从属关系无法从路径看出来。
- 适合：短期不想动构建，或认为“net 是内核核心机制”。

### 方案 B：顶层 `net/`（推荐）

- 优点：
  1. 与 `fs/` 形成同构，规则可一句话说清；
  2. `kernel/linux/{fs,net}` 两个 ABI 层对称，各自的实现对等在顶层；
  3. `kernel/` 回归“核心机制”语义；
  4. 裁剪（`ETH=none`、未来换栈）可以像 `fs/` 一样整目录处理；
  5. `include/net` 已经是对等节点，目录结构终于和头文件结构一致。
- 代价：一次机械迁移 + 构建/文档/工具链路径更新（§5），预计半天以内，
  行为零变化。
- 风险：低。所有引用都是路径字符串，编译器会立刻报错，不存在静默错配。

### 方案 C：留在 `kernel/net`，只做内部分层（折中）

```
kernel/net/{net.c,netdev.c,lwip,lwip_port,services/,demo/}
```
- 优点：改动最小，先解决“测试/演示混在核心目录”的痛点。
- 缺点：`fs/` 与 `net/` 的不对称固化下来；将来再想搬，等于把同样的迁移做两遍。
- 适合：近期有网络功能大改、不想同时动目录。

| | 一致性 | 改动量 | 长期扩展 | 风险 |
|---|---|---|---|---|
| A 现状 | 低 | 0 | 差 | 无 |
| **B 顶层 net/** | **高** | 中 | **好** | 低 |
| C kernel/net + 子目录 | 中 | 小 | 中 | 低 |

---

## 4. 方案 B 的目标树

```
net/
├── net.c                栈初始化、lwip 核心锁、poll 任务
├── netdev.c             网卡抽象（netdev_t + 收包通知）
├── lwip/                上游，保持未修改（继续排除 format/apidoc）
├── lwip_port/           移植层（netif_avatar、sys_arch、lwipopts、cc.h）
├── services/
│   └── dhcp_server.c/h  内建 DHCP（只对 VMM guest 有意义）
└── demo/                非生产代码，NET_DEMO=1 才编/才启动
    ├── http_server.c/h  80/tcp 演示页
    ├── tcp_echo.c/h     1234/tcp
    └── bwtest.c/h       1235/udp
```

配套位置：

```
driver/net/              由 driver/eth/ 改名：virtio_net.c、cvitek_eth.c、drivers.mk
tools/net/               bwtest.ps1、send.py（从驱动目录搬出）
kernel/linux/net/        不动：ksocket.c、sock_syscall.c
include/net/             不动：net.h、netdev.h
include/driver/net.h     不动：net_cfg_t
```

**边界规则（写进注释/文档，避免以后又混）：**

- `net/` 可以包含 `include/net/*`、`driver/net.h`，**不得**包含 `fs/`、`kernel/linux/*`
  （`ksocket.c` 是唯一需要 fd 的，它本来就在 `kernel/linux/net`）；
- `driver/net/` 只能包含 `include/net/netdev.h`、`include/driver/net.h`，
  不直接调 lwIP（现在 virtio/cvitek 是这么做的，保持）；
- `kernel/linux/net/` 只能经 `include/net/net.h` 和 lwIP raw API 访问栈，
  不反向依赖 `net/` 的内部头文件。

---

## 5. 迁移影响面（方案 B）

按依赖顺序，全部是路径/列表更新，无逻辑改动：

**构建**

| 文件 | 改动 |
|---|---|
| `mk/sources.mk` | 新增 `NET_DIR := net`；把 `kernel/net` 的自动发现换成显式 `NET_SRCS`（照 `FS_CORE_SRCS` 的写法）；`KERNEL_LWIP_SRCS` 的过滤前缀改成 `$(NET_DIR)/%`；`NET_DEMO=0` 时从源码列表摘掉 `net/demo/` |
| `mk/vendor.mk` | `LWIP_DIR := net/lwip`、`LWIP_PORT_DIR := net/lwip_port`；旧提示文本同步 |
| `mk/variants.mk` | `nginx_test` 变体的 `net.c` 路径改成 `net/net.c`；`_CFG_SIG` 加 `netdemo$(NET_DEMO)`（源码集合变了，必须触发全量清理） |
| `mk/format.mk` | `FORMAT_DIRS` 加 `net`；`FORMAT_EXCLUDES` 的 `kernel/net/lwip` 改成 `net/lwip` |
| `tools/gen_apidoc.py` | `DEFAULT_ROOTS` 加 `net`；排除项 `kernel/net/lwip/` 改成 `net/lwip/` |

`kobj` 扁平化规则不用改（`net/net.c` → `net_net.o`，`net/lwip_port/x.c` →
`net_lwip_port_x.o`）。`net.c` 里的 `#include "bwtest.h"` 是相对同目录解析，
移动后仍成立；公共头仍走 `-Iinclude`。

**文档/注释**（搜索 `kernel/net`，现在约 10 处）

- `CLAUDE.md`（lwIP 位置、format 说明、NETWORK 段）
- `docs/NETWORK.md`（§1 的路径；顺便修正过时的 `driver/net/virtio_net.c`——改名后反而正确）
- `docs/structure/vendored_code.md`
- `README.md` 的目录树
- `include/klog.h`、`driver/eth/cvitek_eth.c`、`net/*.c` 顶部注释里的路径

**验证**

```bash
make PLATFORM=qemu-virt-{aarch64,riscv64,x86_64} clean
make PLATFORM=qemu-virt-{aarch64,riscv64,x86_64} kernel
make PLATFORM=qemu-virt-x86_64 run-net     # ssh / curl :80 / nc :1234 / bwtest :1235
make apidoc-check
grep -rn "kernel/net" --exclude-dir=.git --exclude-dir=build --exclude-dir=docs/api .  # 应为 0
```

---

## 6. 与归属正交、但应同批做的整理

这些和“搬不搬”无关；不管选 A/B/C 都值得做：

1. **删 `webcam_httpd.c/h`**：无任何调用点，抓帧函数已被掏空（恒 `-1`），
   仍编进三架构；且自身监听 80/tcp，一旦启用与 `http_server` 冲突。
2. **加 `NET_DEMO`（默认 1）**：`http_server / tcp_echo / bwtest` 归入
   `demo/`，`NET_DEMO=0` 时不编译、不初始化；`NGINX_TEST=1` 直接映射成
   `NET_DEMO=0`，可以删掉 `net.c` 里的 `#if defined(RUN_NGINX_TEST)` 特例。
3. **`driver/eth` → `driver/net`**：让目录与 `include/driver/net.h`、
   `driver/net/drivers.mk`、`docs/NETWORK.md` 的写法一致；`bwtest.ps1`、
   `send.py`、`readme.md` 搬到 `tools/net/` 或 `docs/`。
4. **修过时注释**：
   - `docs/NETWORK.md:16` 写 `gw=192.168.7.1（自己）`，代码是 `.2`；
   - `docs/NETWORK.md` §4 同样说“默认网关仍是它自己（.1）”；
   - `bwtest.c:12` 写 `TCP_WND = 4*MSS`，实际 `lwipopts.h` 是 `44*MSS`。
5. **补一条自动化网络用例**：`tests/suites/` 目前一条都没有。可用 QEMU
   `hostfwd` + busybox `nc`/`wget` 验证 80/1234，SSH banner 验证 22。
   这样“测试”回到 `tests/`，内核里只留真服务。
6. **可选**：`ETH=none` 时把 lwIP 和 `net/` 从构建里整体摘掉（现在仍会链接
   926 KB BSS 的池）。属于构建优化，不是本次归属问题。

---

## 7. 什么情况下我会改口，建议 A/C

- **你打算自研 TCP/IP 并深度耦合调度/内存管理**：那 net 是核心机制，
  `kernel/net` 合理；lwIP 只是过渡，届时再搬。
- **网络变成不可裁剪的必选核心**（没有 `ETH=none` 场景）：顶层/内核差别变小，
  留在 `kernel/` 也说得通。
- **近期就要大改网络代码**：不要在同一窗口里同时改目录和逻辑，先按 C 做内部
  分层，等逻辑稳定再搬。

---

## 8. 需要你拍板的两件事

1. **长期栈**：lwIP 是我们长期维护的栈（现状），还是未来会被自研栈替换？
   前者 → 顶层 `net/`；后者 → `kernel/net`，但要接受 lwIP 是临时住户。
2. **是否接受一次构建改动**：方案 B 会动 `mk/sources.mk`、`mk/vendor.mk`、
   `mk/variants.mk`、`mk/format.mk` 和 `tools/gen_apidoc.py`，需要三架构重编验证。
   如果不接受，先走 C，并把本文作为后续依据。

---

## 9. 实施记录（2026-12）

已做：

- `kernel/net/` → `net/`（git mv，保留历史）；
- 内部按 `services/`（dhcp）与 `demo/`（http_server、tcp_echo、bwtest）分层；
- 删除死代码 `webcam_httpd.c/h`（无调用点，抓帧恒失败，且与 http_server 抢 80 端口）；
- 删除未被任何调用点使用的 `netdev_default()`；
- `mk/config.mk` 新增 `NET_DIR`；`mk/sources.mk` 以 `NET_CORE_SRCS` 收编，
  `KERNEL_LWIP_SRCS` 改为按 `net/` 派生；`mk/vendor.mk`、`mk/variants.mk`、
  `mk/format.mk`、`tools/gen_apidoc.py` 同步；
- 全仓 `kernel/net` 路径引用（文档、注释、`.vscode`）已更新；
- 顺手修正 `docs/NETWORK.md` 的网关（.1 → .2）与驱动路径（`driver/net` → `driver/eth`）、
  `bwtest.c` 里过时的 `TCP_WND = 4*MSS`（实际 44*MSS）。

未做（留待后续）：

- `NET_DEMO` 编译开关与 `NGINX_TEST` 特例的合并；
- `driver/eth` → `driver/net` 改名、脚本迁 `tools/net/`；
- `tests/suites/` 的网络用例；
- `ETH=none` 时把 lwIP 整体摘出构建（926 KB BSS）。
