# RTL8852BE 驱动架构审计与重构路线

本文只讨论 **RK3588 / RTL8852BE / 当前能跑的 STA 驱动**（`WIFI=rtl8852be`）。
目标不是重写，而是把已经验证过的硬件路径、MLME、WPA2 和 lwIP 接缝拆成
可维护的层次，给后续的 AP 模式、5 GHz、WPA3、速率控制、重连/漫游留接口。

基线：`5f604ed`（M0）之后到 `54bf1a2`（RX skb 泄漏修复）的 23 个提交。
“能跑”的定义：RK3588 真机，WPA2-PSK 4-way + CCMP，wl0 DHCP，
`ping 8.8.8.8` 0% loss，`pip download` 成功。

---

## 1. 提交梳理（`5f604ed..54bf1a2`）

23 个提交，约 80 个文件、+6.3k 行。按阶段分组：

| 阶段 | 提交 | 结果 |
|---|---|---|
| M1a：Linux shim | `3cc855c` `d0c9965` `fad9db0` `59a6cbe` `becdd47` `cc67d6a` `b17a06f` | rtw89 的 pci/efuse/table/core/phy 能编进内核；MMIO smoke 读到真寄存器 |
| M1：FWDL | `6bd740a` | `rtw89_pci_probe()` + 固件下载成功，C2H/FWDL_OK 通 |
| M2/M2b：MAC/BB/RF + beacon | `ee0742b` `1586726` | `core_start`，MAC/BB/RF 起来，扫描到真实 beacon |
| M3：自研 MLME | `7f8c997` `f9c232f` | 自写 probe/auth/assoc，不依赖 mac80211；WPA2 配置集中 |
| M4：WPA2 + CCMP | `6a7f633` `76786ad` `0c39d8a` `7a137c3` `8f2ab88` | 4-way 握手、PTK/GTK、CAM、CCMP 数据帧；硬件上 ARP/DHCP 通 |
| M4 加固 | `ea4d8f1` | 修偶发 assoc timeout：settle delay + 3 次重试 |
| M5：lwIP | `37b9ddd` `bce15f5` | wl0 netif、DHCP、ping、TCP 下载 |
| 长跑/DMA | `d6224a4` `54bf1a2` | RX buffer 4096、RX skb 释放，修 `-ENOMEM` |
| 控制面 | `a6af8e5` | rtnetlink 暴露 wl0；default route 可切 av0/wl0 |

其中 `becdd47`、`76786ad`、`0c39d8a`、`7a137c3` 是 WIP 提交，保留在历史里方便
bisect；后续重构不需要 squash 它们。

当前 `HEAD` 的驱动是 **C + vendored rtw89 硬件层 + 自研 WPA2/MLME**，没有
mac80211/cfg80211，也没有 Rust。

---

## 2. 现在的实际分层

```text
                    driver/wifi/rtl8852be.c (687)
        PCIe ECAM/iATU/BAR、capability、固件头解析、driver entry、/proc 状态
                              |
                    rtw89_port/probe.c (288)
        rtw89_pci_probe -> core_start -> wpa selftest -> mlme_init
        -> rtw89_port_rx_probe(): 扫 1/6/11/36/149 -> rtw89_mlme_connect()
                              |
          +-------------------+-------------------+
          |                                       |
 driver/wifi/rtw89 (vendored)              rtw89_port/mlme.c (1419)
 pci/fw/mac/phy/cam/...                     AP 表、scan、auth/assoc、
          |                                 EAPOL/4-way、CAM key、
 rtw89_port/linux_rt.c (607)                数据 RX 解包、数据 TX、
 PCI config/DMA/skb/固件加载                 lwIP 回调、统计 globals
 rtw89_port/rt.c (170)                            |
 MMIO/hci_ops/smoke test                          |
 rtw89_port/stubs.c (122)                         |
 mac80211/cfg80211 占位                            |
          |                                       |
          +-------------------+-------------------+
                              |
              net/lwip_port/netif_wifi.c (234)
              lwIP netif、DHCP、pbuf<->以太网帧
```

### 2.1 启动/连接流程

```text
driver_rtl8852be.probe()
  -> rtl8852be_probe()
       -> PCIe link/ATU/BAR/firmware header
       -> rtw89_port_probe()
            -> rtw89_pci_probe()            (上游: core_init + FWDL)
            -> rtw89_core_start()           (MAC/BB/RF/HCI)
            -> rtw89_wpa_selftest()
            -> rtw89_mlme_init()
            -> rtw89_port_rx_probe()
                 -> 扫 5 个信道（每信道 15 × 20ms）
                 -> rtw89_mlme_connect()    (auth/assoc/4-way，重试)
  -> net_init()
       -> wifi_netif_add()                  (要求已经 linked)
       -> dhcp_start()
```

这条链把 **probe、硬件初始化、扫描、关联、WPA2 握手** 全塞在驱动 probe 里，
启动时阻塞数秒；而且 `wifi_netif_add()` 要求 `wifi_link_is_up()`，所以连接
必须先于 netif 完成。后续做 AP/重连/切换信道时，这个顺序会非常难改。

### 2.2 TX

```text
lwIP netif->linkoutput
  -> wifi_link_send_eth()                   (P0 后)
  -> rtw89_mlme_send_eth()
  -> mlme_tx_ccmp()                         (插 CCMP 头、递增 PN)
  -> mlme_tx_ex_sec()                       (填 rtw89_core_tx_request)
  -> alloc_skb() -> rtw89_hci_tx_write() -> PCIe TX ring
```

### 2.3 RX

```text
PCIe RX ring -> rtw89_core_rx()
  -> ieee80211_rx_napi() 桩
  -> rtw89_mlme_rx_mgmt()
  -> mlme_rx_data()                         (QoS/HT ctrl/CCMP/LLC)
  -> mlme_deliver_eth()
  -> wifi_link RX callback                  (P0 后)
  -> wifi_netif_input() -> lwIP
```

EAPOL 帧走同一 RX 路径，`mlme_rx_data()` 里识别 `0x888e` 后进入
`mlme_handle_msg1/msg3`。

---

## 3. 具体问题

### P1：probe 承担了连接状态机（最高优先级）

`rtw89_port/probe.c` 的 `rtw89_port_rx_probe()` 在 probe 里：

- 扫 5 个信道；
- 调 `rtw89_mlme_connect()`；
- 失败还会重试、deauth、重新 set_channel。

后果：

- 启动时间被 WiFi 连接绑死；
- 没有“未连接/扫描中/认证中/已连接/断开”的明确状态；
- 断线重连、切 AP、AP 模式都无处挂；
- `wifi_netif_add()` 反过来要求 `wifi_link_is_up()`，进一步锁死顺序。

### P2：`mlme.c` 是 god object

1419 行里同时有：

- AP 表/beacon/probe response 解析；
- auth/assoc/deauth 帧构造与重试；
- WPA2/EAPOL msg1/msg3、PTK/GTK；
- CAM/addr key 安装（直接调 `rtw89_cam_*`/`rtw89_fw_h2c_*`）；
- 数据帧 CCMP TX、RX LLC 解包、以太网重组；
- lwIP RX 回调；
- 20+ 个全局计数器；
- 硬编码 SSID/PSK。

任何一个功能改动都要在同一个文件里碰硬件、协议和网络栈，回归面太大。

### P3：driver 和 net 双向依赖

- `mlme.c` include `net/wifi_netif.h`，直接调 `wifi_netif_input()`；
- `net/lwip_port/netif_wifi.c` 本地 `extern int rtw89_mlme_*`，直接调 MLME；
- `probe.c` / `rtl8852be.c` 的状态输出又调 `wifi_netif_get_ip()`。

P0 已经切断 **数据面** 的双向依赖（见 §5），但状态/控制面仍然耦合。

### P4：全局计数器和跨文件 `extern`

`probe.c` 的 status dump 里有近 20 行函数内 `extern u32 rtw89_*`；
`mlme.c` 里同名全局定义。新增一个计数器要改三个文件，且没有结构体边界。

### P5：配置写死

`mlme.c` 顶部：

```c
const char rtw89_wpa_ssid[] = "yeteng-AAA1";
const char rtw89_wpa_psk[]  = "1234567890";
```

没有 `wifi_config`、没有 scan/connect API、没有控制面；换 SSID 要重编内核。

### P6：总线/平台和驱动混在一起

`rtl8852be.c` 同时负责：

- RK3588 pcie2x1l0 的 iATU/ECAM/BAR 重定位；
- 8852BE 的 PCI ID/capability；
- 固件头解析；
- 调 `rtw89_port_probe()`；
- `/proc/wifi` 的 stage 字符串。

这些是三种不同生命周期的东西：SoC PCIe 控制器、PCIe 设备、WiFi 驱动。

### P7：Linux shim 内部也没有边界

- `rtw89_os.h` 874 行：基础类型、Linux 宏、`sk_buff`、`net_device`、
  `ieee80211_hw`、workqueue、DMA 类型全在一个头里；
- `linux_rt.c` 607 行：PCI config、IRQ、DMA 分配器、skb、固件加载、NAPI、
  seq_file 全在一个文件；
- `rt.c` 还保留 M1c 的 `rtw89_port_smoke_test()`；
- `stubs.c` 的 `ieee80211_is_beacon(void)` 等签名和上游原型不一致，靠
  “调用点没有原型/ABI 碰巧兼容”工作，改一个调用点就可能踩。

### P8：没有硬件抽象接口

MLME 直接调 `rtw89_mac_add_vif()`、`rtw89_fw_h2c_*()`、`rtw89_cam_*()`、
`rtw89_hci_tx_write()`。这意味着 MLME 和 rtw89 内部结构强绑定，无法：

- 用 host model 跑 MLME；
- 换一颗芯片；
- 加 AP 模式时复用同一套 802.11 状态机。

### P9：没有测试边界

`wpa.c` 是纯函数，有 selftest，这是好的；但 scan/MLME/数据路径都只能在
真机上验证。每次改 MLME 都要上板，回归成本高。

### P10：轮询模式下 RX 环满/RDU 后可能停摆（2026-12-06 观察）

当前没有注册 PCIe MSI/IRQ，完全靠 `net-poll` 调 `napi_poll()`。如果
net-poll 被长操作（DNS/TCP/大包）占住，256 个 RXBD 可能被硬件填满并
触发 RDU；之后 `rtw89_pci_rxbd_recalc()` 看不到新帧，RX 计数器冻结，
但 TX 仍能发（`tx_err=0`）。

现场：`rx frames=7984` 后 `beacons/data` 不再增长，`ping`/`wget` 都收不到
回复；重启恢复。P0 只改了 RX 回调，不碰 RX 环，理论上不是 P0 引入，
但需要在做 AP/重连之前单独修：轮询侧检测 RDU、消费/重置 RX ring，或者
恢复 IRQ/NAPI 调度。该问题与“`tx eth ERR -12`（DMA 泄漏）”是两件事。

---

## 4. 目标分层

```text
                控制面（/proc、netlink、ioctl、配置文件）
                              |
                    wifi_core（硬件无关）
        state machine / scan / auth / assoc / EAPOL / keys / data
                 |                              |
          wifi_hw_ops                     wifi_link data API
                 |                              |
        rtw89 glue + HAL                 net/lwip_port/netif_wifi.c
        （Linux shim、CAM、H2C）          （只做 lwIP 适配）
                 |
        rtl8852be bus
        （PCIe/ATU/BAR/DMA/FW）
```

### 4.1 目录建议

```text
driver/wifi/
  core/                     # 新：硬件无关
    wifi_core.c             # 状态机、生命周期、config
    wifi_core.h
    scan.c                  # AP 表、beacon/probe 解析、scan 结果
    mlme.c                  # auth/assoc/deauth 帧与状态
    eapol.c                 # 4-way / msg1..msg4 / key derivation
    data.c                  # 802.11 data <-> Ethernet、LLC/SNAP
    stats.c                 # struct wifi_stats
  rtw89_glue/               # 现 rtw89_port，只做 Linux/rtw89 适配
    os/                     # kmalloc/time/skb/dma/pci/irq
    stubs/                  # mac80211/cfg80211 占位（签名要正确）
    link.c                  # wifi_hw_ops 的 rtw89 实现（VIF/CAM/H2C/tx）
  rtl8852be/                # 现 rtl8852be.c，只做 PCIe/设备
    pci.c                   # RK3588 iATU/BAR/ECAM
    probe.c                 # PCI probe -> rtw89 probe，不连接
    fw.c                    # 固件头/加载策略
    ids.c
  rtw89/                    # vendored，保持不动
```

`include/driver/wifi_link.h` 是跨层数据面接口；控制面 API 可以放
`include/driver/wifi_core.h`。

### 4.2 关键接口

```c
/* 硬件无关 core -> 硬件 */
struct wifi_hw_ops {
    int (*add_vif)(void *hw, const struct wifi_vif *vif);
    int (*remove_vif)(void *hw, const struct wifi_vif *vif);
    int (*set_channel)(void *hw, u8 ch, u8 band);
    int (*install_key)(void *hw, const struct wifi_key *key);
    int (*tx_mgmt)(void *hw, const u8 *frame, size_t len);
    int (*tx_data)(void *hw, const u8 *frame, size_t len);
    int (*get_mac)(void *hw, u8 mac[6]);
};

/* core -> 网络栈（P0 已实现） */
wifi_link_register_rx(cb, ctx);
wifi_link_send_eth(frame, len);
wifi_link_poll();
```

控制面：

```c
int wifi_core_init(struct wifi_hw_ops *ops, void *hw);
int wifi_core_start(struct wifi_core *w);
int wifi_core_scan(struct wifi_core *w);
int wifi_core_connect(struct wifi_core *w, const struct wifi_config *cfg);
int wifi_core_disconnect(struct wifi_core *w);
void wifi_core_poll(struct wifi_core *w);
void wifi_core_get_stats(struct wifi_core *w, struct wifi_stats *out);
```

`struct wifi_config` 至少包含：

```c
char ssid[33];
char psk[64];
enum wifi_mode { STA, AP } mode;
u8 channel;
u8 band;
enum wifi_security { OPEN, WPA2_PSK, WPA3_SAE } security;
```

### 4.3 生命周期

目标顺序（与现在相反）：

```text
probe:
  PCIe/ATU/BAR -> rtw89_pci_probe -> core_start -> wifi_core_init
  （只初始化硬件，不扫描、不连接）

net_init:
  wifi_netif_add()             # netif 先存在，link down
  wifi_core_connect(cfg)       # 异步/可重试
  link up 事件 -> netif_set_link_up() + dhcp_start()
```

这样：

- 未连接时 wl0 仍然存在（`NO-CARRIER`），DHCP 不启动；
- 重连/换 AP 只动 core 状态机；
- AP 模式可以在 `wifi_core_start` 里选 VIF 类型；
- 启动不再被扫描阻塞。

### 4.4 RX 完成通知：现在 poll，IRQ 预留

当前（无 IRQ）：

```text
net_poll_once()
  -> wifi_link_poll()
  -> rtw89_mlme_poll_once()
  -> rtw89_pci_napi_poll()
```

未来 IRQ 后端不改变 netif/core 的接口，只改变“谁在什么时候调
`wifi_link_poll()`”：

```c
enum wifi_rx_mode { WIFI_RX_POLL, WIFI_RX_IRQ };

struct wifi_bus_ops {
    int  (*irq_install)(void *bus, void (*kick)(void *), void *ctx);
    void (*irq_enable)(void *bus);
    void (*irq_disable)(void *bus);
    void (*irq_ack)(void *bus);
    /* RDU/ring stuck 恢复；poll 后端也可以调用 */
    int  (*rx_recover)(void *bus);
};
```

约束：

- ISR 里只 `ack` + `schedule`，**不**调 `wifi_link_poll()` 以外的协议代码，
  不分配 skb、不碰 lwIP；
- bottom half / NAPI / workqueue 最终仍调 `wifi_link_poll()`；它保持为
  “处理一次 RX”的唯一入口；
- `rtw89_pci_napi_poll()` 可以直接复用为 IRQ 后端；
- 中断注册/亲和性属于 P4 的 bus 层，core/net 不感知；
- P10 的 RDU 恢复放在 `wifi_bus_ops->rx_recover()`，poll 模式也可以由
  watchdog 调用，不必等 IRQ。

现在只保留这个设计，不写 IRQ 代码。

### 4.5 状态机

建议显式状态：

```text
IDLE -> SCANNING -> AUTH -> ASSOC -> EAPOL -> LINKED
  ^        |          |       |        |        |
  +--------+----------+-------+--------+--------+ (timeout/error)
```

每个状态有：

- 入口动作（发帧/起定时器）；
- 超时（`wifi_core_poll()` 推进）；
- 重试上限；
- 退出动作（清 key/VIF、deauth）。

当前 `mlme_poll(20)` 的 `msleep` 轮询可以保留在临时同步路径，但最终应由
`wifi_core_poll()` + kernel timer/workqueue 驱动。

---

## 5. 已经完成的 P0 / P1

本次改动只做 **数据面解耦**，不改行为：

- 新增 `include/driver/wifi_link.h`：
  - `wifi_link_register_rx()`
  - `wifi_link_get_mac()`
  - `wifi_link_is_up()`
  - `wifi_link_send_eth()`
  - `wifi_link_poll()`
- `driver/wifi/rtw89_port/mlme.c`：
  - 删除 `#include "net/wifi_netif.h"`；
  - RX 解包后调用注册的 callback，而不是直接调 `wifi_netif_input()`；
  - 在文件尾部提供 `wifi_link_*` 包装。
- `net/lwip_port/netif_wifi.c`：
  - 删除本地 `extern int rtw89_mlme_*`；
  - 只使用 `wifi_link_*`；
  - `wifi_netif_add()` 注册 `wifi_netif_rx` callback。

验证（真机，默认路由切 wl0，启动后立即测）：

```text
ping -c 5 -s 1000 8.8.8.8 -> 5/5，0% loss
eth: tx_ok=26 tx_err=0 (mem=0 nospc=0 other=0)
```

TCP 路径没有改变（RX 回调最终仍调用原来的 `wifi_netif_input`），但
长时间运行后观察到 P10 的 RX 环停摆；它和 P0 的数据面解耦是两个问题。
这一步之后，**数据面**不再有 driver -> lwIP 的 include/函数依赖。

### P1（已完成）：统计/状态结构

- `include/driver/wifi_link.h` 增加 `struct wifi_link_stats` 和
  `wifi_link_get_stats()`；`mlme.c` 一次性拷贝所有计数器；
- `probe.c` 删除函数内 20+ 个 `extern u32 ...`，只读 stats；
- `rtl8852be.c` 的 stage 判断改用 `wifi_link_is_up()`/stats，不再读 lwIP IP；
- `probe.c` 删除 `netif:` 行；driver 侧不再 include `net/`；
- `/proc/wifi` 只保留硬件/MLME 统计，末尾 `stage: M5 (wl0 up, DHCP)`；
  地址查 `ip addr`（netlink 已显示 wl0）。

验证（真机，重启后立即测）：

```text
ip addr                  -> wl0 inet 192.168.1.200/24
stage: M5 (wl0 up, DHCP)
ping -c 5 -s 1000 8.8.8.8 -> 5/5，0% loss
eth: tx_ok=9 tx_err=0 (mem=0 nospc=0 other=0)
```

这样 driver 和 net 的 include 依赖只剩 **net -> driver** 单向
（`netif_wifi.c` 用 `wifi_link.h`），符合目标分层。

---

## 6. 迁移计划

按“每一步都能编译、能上板、能回滚”拆：

### P1：统计/状态结构（已完成）

- `struct wifi_link_stats` + `wifi_link_get_stats()`；
- `probe.c` 删除函数内 `extern u32 ...`；
- driver 不再 include `net/`，`/proc/wifi` 不再显示 lwIP IP；
- 格式化仍在 `probe.c`，P4 可以再移到 `status.c`。

验收：`/proc/wifi` 字段完整；`ip addr` 显示 wl0；ping 5/5。

### P2：拆 `mlme.c`（机械拆分，不改行为）

- `scan.c`：`mlme_note_ap`、beacon/probe 解析、AP 表、`rtw89_mlme_set_channel`；
- `mlme.c`：auth/assoc/deauth、VIF/port；
- `eapol.c`：`mlme_handle_msg1/msg3`、msg2/msg4、PTK/GTK；
- `data.c`：`mlme_tx_ccmp`、`mlme_rx_data`、`mlme_deliver_eth`；
- `stats.c`：计数器；
- 保留现有 `rtw89_mlme_*` 对外符号，先不改调用方。

验收：编译 + 上板 ping；diff 只移动代码，不改逻辑。

### P3：生命周期/config

- `rtw89_port_probe()` 只做 `pci_probe` + `core_start` + `wifi_core_init`；
- 删除 `rtw89_port_rx_probe()` 里的扫描/连接；
- `net_init()` 先加 netif（link down），再 `wifi_core_connect(cfg)`；
- 加 `wifi_config`，从 `/etc/wifi.conf` 或编译期默认值读取；
- link-up 回调里 `netif_set_link_up()` + `dhcp_start()`；
- 加 `wifi_core_disconnect()`/重连。

验收：开机不连接也能进 shell；连接成功自动 DHCP；断线重连。

### P4：总线/OS 拆分

- `rtl8852be.c` 拆 `pci.c`/`probe.c`/`fw.c`/`ids.c`；
- `rtw89_os.h` 拆 `types.h`/`skb.h`/`netdev.h`/`mac80211_types.h`；
- `linux_rt.c` 拆 `os_mem.c`/`os_pci.c`/`os_dma.c`/`os_skb.c`/`os_fw.c`；
- `rt.c` 的 smoke test 移到 `debug.c` 或删除；
- `stubs.c` 按 mac80211/cfg80211/regd 拆，并修正原型。

验收：无行为变化；`make clean` + 三架构编译（WiFi 仅 aarch64）。

### P5：功能

在 P3 的 config/state 上做：

- AP 模式（beacon、BSS、station table、DHCP server）；
- 5 GHz / 信道切换；
- WPA3-SAE；
- 速率控制（现在固定 CCK1）；
- GTK rekey、DHCP 续约；
- netlink/ioctl 控制面（scan/connect/disconnect）；
- 长跑/吞吐测试。

---

## 7. 结论

- 现在这份驱动**能跑**，但“能跑”是靠 `probe -> scan -> connect -> lwIP`
  一条直线堆出来的；功能一多就会互相踩。
- 不建议推倒重写硬件层：`rtw89` + 我们已经验证过的 PCIe/FWDL/CAM/CCMP
  路径是最贵的资产。
- 建议按 P0→P5 做**渐进式分层**：数据面解耦（P0）和统计/状态（P1）
  已完成；下一步拆 MLME、改生命周期、拆总线/OS，最后加功能。
- 评价一个重构步骤的标准：**能单独编译、能上板 ping、失败能回滚**。
  任何需要同时改 MLME、netif、probe 的“大重构”都不做。
