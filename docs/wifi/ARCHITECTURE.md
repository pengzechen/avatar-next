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
                    rtw89_adapter/probe.c (190)
        rtw89_pci_probe -> core_start -> wpa selftest
        -> wifi_station_start(): MLME init -> 扫 1/6/11/36/149 -> connect
                              |
          +-------------------+-------------------+
          |                                       |
 driver/wifi/rtw89 (vendored)              driver/wifi/station/*.c
 pci/fw/mac/phy/cam/...                     station.c: 状态/TX/RX/入口
          |                                 scan.c/join.c/eapol.c/data.c
 linux_compat/linux_compat.c (798)                      |
 PCI config/DMA/skb/固件加载                数据面回调
 rtw89_adapter/hci.c (170)                            |
 MMIO/hci_ops/smoke test                          |
 mac80211/mac80211_*.c (325)                      |
 cfg80211/生命周期占位 + RX/TX 真实现               |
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
       -> rtw89_adapter_probe()
            -> rtw89_pci_probe()            (上游: core_init + FWDL)
            -> rtw89_core_start()           (MAC/BB/RF/HCI)
            -> wifi_wpa_selftest()
            -> wifi_station_start()
                 -> station: MLME init
                 -> 扫 5 个信道（每信道 15 × 20ms）
                 -> auth/assoc/4-way（重试）
  -> net_init()
       -> wifi_netif_add()                  (要求已经 linked)
       -> dhcp_start()
```

probe 现在只做硬件初始化，然后调 `wifi_station_start()`；扫描/关联/WPA2
已经归 station。启动仍会阻塞数秒，而且 `wifi_netif_add()` 仍要求
`wifi_data_path_is_ready()`，所以下一步才是生命周期反转（netif 先 add、
link up 后再 DHCP）。

### 2.2 TX

```text
lwIP netif->linkoutput
  -> wifi_data_path_transmit()                   (数据面边界 后)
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
  -> wifi_data_path RX callback                  (数据面边界 后)
  -> wifi_netif_input() -> lwIP
```

EAPOL 帧走同一 RX 路径，`mlme_rx_data()` 里识别 `0x888e` 后进入
`mlme_handle_msg1/msg3`。

---

## 3. 具体问题

### probe 曾承担连接状态机（已解）

`rtw89_adapter/probe.c` 现在只做 `pci_probe/core_start`，然后调用
`wifi_station_start()`；扫描/连接已移到 `station/station.c`。历史上这里曾：

- 扫 5 个信道；
- 调 `rtw89_mlme_connect()`；
- 失败还会重试、deauth、重新 set_channel。

后果：

- 启动时间被 WiFi 连接绑死；
- 没有“未连接/扫描中/认证中/已连接/断开”的明确状态；
- 断线重连、切 AP、AP 模式都无处挂；
- `wifi_netif_add()` 反过来要求 `wifi_data_path_is_ready()`，进一步锁死顺序。

### `mlme.c` 曾是单体模块（已拆）

原来 1457 行的 `mlme.c` 已拆成 `station/station.c`、`scan.c`、`join.c`、
`eapol.c`、`data.c`；仍保留的共享状态在 `station_internal.h`。

- AP 表/beacon/probe response 解析；
- auth/assoc/deauth 帧构造与重试；
- WPA2/EAPOL msg1/msg3、PTK/GTK；
- CAM/addr key 安装（直接调 `rtw89_cam_*`/`rtw89_fw_h2c_*`）；
- 数据帧 CCMP TX、RX LLC 解包、以太网重组；
- lwIP RX 回调；
- 硬编码 SSID/PSK。

计数器已经拆到 `driver/wifi/station/stats.c`（统计快照的一部分），但
scan/auth/assoc/EAPOL/data 仍在一个文件里。

任何一个功能改动都要在同一个文件里碰硬件、协议和网络栈，回归面太大。

### driver 与 net 的双向依赖（数据/状态已收窄）

历史问题：

- `mlme.c` include `net/wifi_netif.h`，直接调 `wifi_netif_input()`；
- `net/lwip_port/netif_wifi.c` 本地 `extern int rtw89_mlme_*`；
- `probe.c` / `rtl8852be.c` 状态输出调 `wifi_netif_get_ip()`。

数据面边界（§5）已把 RX/TX 改成 `wifi_data_path_*`，统计快照又把状态
改成 `wifi_station_get_stats()`；现在 `driver/wifi` 不再 include `net/`。
剩下的控制面（scan/connect）还没有 net 侧 API，等生命周期反转时一起做。

### 跨文件全局计数器（已收窄）

历史上 `probe.c` 的 status dump 里有近 20 行函数内 `extern u32 rtw89_*`。
统计快照把它改成 `struct wifi_station_stats`；新增计数器只需改
`mlme.c` 的填充处和 `stats` 结构，不再跨三个文件。

### 配置写死

`mlme.c` 顶部：

```c
const char rtw89_wpa_ssid[] = "yeteng-AAA1";
const char rtw89_wpa_psk[]  = "1234567890";
```

没有 `wifi_config`、没有 scan/connect API、没有控制面；换 SSID 要重编内核。

### 总线/平台/驱动混在一起

`rtl8852be.c` 同时负责：

- RK3588 pcie2x1l0 的 iATU/ECAM/BAR 重定位；
- 8852BE 的 PCI ID/capability；
- 固件头解析；
- 调 `rtw89_adapter_probe()`；
- `/proc/wifi` 的 stage 字符串。

这些是三种不同生命周期的东西：SoC PCIe 控制器、PCIe 设备、WiFi 驱动。

### OS 适配层没有边界

- `rtw89_os.h` 874 行：基础类型、Linux 宏、`sk_buff`、`net_device`、
  `ieee80211_hw`、workqueue、DMA 类型全在一个头里；
- `linux_compat/linux_compat.c` 798 行：PCI config、IRQ、DMA 分配器、skb、固件加载、NAPI、
  seq_file 全在一个文件；
- `rtw89_adapter/hci.c` 还保留 M1c 的 `rtw89_adapter_smoke_test()`；
- `mac80211_compat.c` 的 `ieee80211_is_beacon(void)` 等签名和上游原型不一致，靠
  “调用点没有原型/ABI 碰巧兼容”工作，改一个调用点就可能踩。

### 缺少硬件抽象接口

MLME 直接调 `rtw89_mac_add_vif()`、`rtw89_fw_h2c_*()`、`rtw89_cam_*()`、
`rtw89_hci_tx_write()`。这意味着 MLME 和 rtw89 内部结构强绑定，无法：

- 用 host model 跑 MLME；
- 换一颗芯片；
- 加 AP 模式时复用同一套 802.11 状态机。

### 缺少测试边界

`security/wpa.c` 是纯函数，有 selftest，这是好的；但 scan/MLME/数据路径都只能在
真机上验证。每次改 MLME 都要上板，回归成本高。

### 轮询模式 RX RDU 停摆（2026-12-06 观察）

当前没有注册 PCIe MSI/IRQ，完全靠 `net-poll` 调 `napi_poll()`。如果
net-poll 被长操作（DNS/TCP/大包）占住，256 个 RXBD 可能被硬件填满并
触发 RDU；之后 `rtw89_pci_rxbd_recalc()` 看不到新帧，RX 计数器冻结，
但 TX 仍能发（`tx_err=0`）。

现场：`rx frames=7984` 后 `beacons/data` 不再增长，`ping`/`wget` 都收不到
回复；重启恢复。数据面边界只改了 RX 回调，不碰 RX 环，理论上不是这次改动引入，
但需要在做 AP/重连之前单独修：轮询侧检测 RDU、消费/重置 RX ring，或者
恢复 IRQ/NAPI 调度。该问题与“`tx eth ERR -12`（DMA 泄漏）”是两件事。

---

## 4. 目标分层

```text
                控制面（/proc、netlink、ioctl、配置文件）
                              |
                    wifi_station（硬件无关）
        state machine / scan / auth / assoc / EAPOL / keys / data
                 |                              |
          wifi_hw_ops                     wifi_data_path data API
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
  station/                  # 802.11 STA：控制面 + 数据面
    station.c               # 生命周期、状态机、config
    station_internal.h      # station 内部共享状态/原型
    scan.c                  # BSS 表、beacon/probe、信道选择
    join.c                  # auth/assoc/deauth、VIF/port、重试
    eapol.c                 # WPA2 4-way、PTK/GTK、key install
    data.c                  # 802.11 data <-> Ethernet、LLC/SNAP、CCMP
    stats.c                 # 计数器与快照
  security/                 # 硬件无关的 802.11 安全原语
    wpa.c                   # WPA2-PSK / PBKDF2 / PRF / AES-KW
    wpa.h
  mac80211/                 # mac80211/cfg80211 兼容层（不是完整 mac80211）
    mac80211_compat.c       # cfg80211/帧分类/生命周期占位 + 信道频率
    mac80211_rx.c           # RX 交给自研 MLME
    mac80211_tx.c           # TX 完成释放 skb
  linux_compat/             # Linux kernel API shim
    include/                # linux/、net/mac80211.h、rtw89_os.h
    linux_compat.c          # PCI/DMA/skb/firmware/NAPI
  rtw89_adapter/            # rtw89 专属适配
    hci.c                   # MMIO/hci_ops
    hw_ops.c                # wifi_hw_ops 的 rtw89 实现（VIF/CAM/H2C/tx）
    probe.c                 # rtw89_pci_probe/core_start，不连接
  rtl8852be/                # PCIe 设备/板级
    rk3588_pcie.c           # RK3588 iATU/BAR/ECAM
    probe.c                 # 设备探测、固件头
    firmware.c              # 固件加载策略
    ids.c
  rtw89/                    # vendored，保持不动
```

`include/driver/wifi_data_path.h` 是跨层数据面接口；控制面 API 可以放
`include/driver/wifi_station.h`。

### 4.2 关键接口

```c
/* station -> 硬件 */
struct wifi_hw_ops {
    int (*add_vif)(void *hw, const struct wifi_vif *vif);
    int (*remove_vif)(void *hw, const struct wifi_vif *vif);
    int (*set_channel)(void *hw, u8 ch, u8 band);
    int (*install_key)(void *hw, const struct wifi_key *key);
    int (*tx_mgmt)(void *hw, const u8 *frame, size_t len);
    int (*tx_data)(void *hw, const u8 *frame, size_t len);
    int (*get_mac)(void *hw, u8 mac[6]);
};

/* station -> 网络栈（数据面边界已实现） */
wifi_data_path_register_rx(cb, ctx);
wifi_data_path_transmit(frame, len);
wifi_data_path_poll();
```

控制面：

```c
int wifi_station_init(struct wifi_hw_ops *ops, void *hw);
int wifi_station_start(struct wifi_station *w);
int wifi_station_scan(struct wifi_station *w);
int wifi_station_connect(struct wifi_station *w, const struct wifi_config *cfg);
int wifi_station_disconnect(struct wifi_station *w);
void wifi_station_poll(struct wifi_station *w);
void wifi_station_get_stats(struct wifi_station *w, struct wifi_station_stats *out);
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
  PCIe/ATU/BAR -> rtw89_pci_probe -> core_start -> wifi_station_init
  （只初始化硬件，不扫描、不连接）

net_init:
  wifi_netif_add()             # netif 先存在，link down
  wifi_station_connect(cfg)       # 异步/可重试
  link up 事件 -> netif_set_link_up() + dhcp_start()
```

这样：

- 未连接时 wl0 仍然存在（`NO-CARRIER`），DHCP 不启动；
- 重连/换 AP 只动 core 状态机；
- AP 模式可以在 `wifi_station_start` 里选 VIF 类型；
- 启动不再被扫描阻塞。

### 4.4 RX 完成通知：现在 poll，IRQ 预留

当前（无 IRQ）：

```text
net_poll_once()
  -> wifi_data_path_poll()
  -> rtw89_mlme_poll_once()
  -> rtw89_pci_napi_poll()
```

未来 IRQ 后端不改变 netif/core 的接口，只改变“谁在什么时候调
`wifi_data_path_poll()`”：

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

- ISR 里只 `ack` + `schedule`，**不**调 `wifi_data_path_poll()` 以外的协议代码，
  不分配 skb、不碰 lwIP；
- bottom half / NAPI / workqueue 最终仍调 `wifi_data_path_poll()`；它保持为
  “处理一次 RX”的唯一入口；
- `rtw89_pci_napi_poll()` 可以直接复用为 IRQ 后端；
- 中断注册/亲和性属于后续 Bus/OS 分离的 bus 层，station/net 不感知；
- RX RDU 恢复放在 `wifi_bus_ops->rx_recover()`，poll 模式也可以由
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
- 超时（`wifi_station_poll()` 推进）；
- 重试上限；
- 退出动作（清 key/VIF、deauth）。

当前 `mlme_poll(20)` 的 `msleep` 轮询可以保留在临时同步路径，但最终应由
`wifi_station_poll()` + kernel timer/workqueue 驱动。

---

## 5. 已完成的边界工作

本次改动只做 **数据面解耦**，不改行为：

- 新增 `include/driver/wifi_data_path.h`：
  - `wifi_data_path_register_rx()`
  - `wifi_data_path_get_mac()`
  - `wifi_data_path_is_ready()`
  - `wifi_data_path_transmit()`
  - `wifi_data_path_poll()`
- `driver/wifi/station/station.c`：
  - 删除 `#include "net/wifi_netif.h"`；
  - RX 解包后调用注册的 callback，而不是直接调 `wifi_netif_input()`；
  - 在文件尾部提供 `wifi_data_path_*` 包装。
- `net/lwip_port/netif_wifi.c`：
  - 删除本地 `extern int rtw89_mlme_*`；
  - 只使用 `wifi_data_path_*`；
  - `wifi_netif_add()` 注册 `wifi_netif_rx` callback。

验证（真机，默认路由切 wl0，启动后立即测）：

```text
ping -c 5 -s 1000 8.8.8.8 -> 5/5，0% loss
eth: tx_ok=26 tx_err=0 (mem=0 nospc=0 other=0)
```

TCP 路径没有改变（RX 回调最终仍调用原来的 `wifi_netif_input`），但
长时间运行后观察到 RX RDU 停摆；它和数据面边界解耦是两个问题。
这一步之后，**数据面**不再有 driver -> lwIP 的 include/函数依赖。

### 统计快照（已完成，`station/stats.c`）

- `include/driver/wifi_station.h` 增加 `struct wifi_station_stats`；
  `driver/wifi/station/stats.c` 定义计数器和 `wifi_station_get_stats()`；
  `mlme.c` 通过 `station/station_internal.h` 递增；
- `probe.c` 删除函数内 20+ 个 `extern u32 ...`，只读 stats；
- `rtl8852be.c` 的 stage 判断改用 `wifi_data_path_is_ready()`/stats，不再读 lwIP IP；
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
（`netif_wifi.c` 用 `wifi_data_path.h`），符合目标分层。

---

## 6. 迁移计划

按“每一步都能编译、能上板、能回滚”拆：

### 统计快照（已完成）

- `struct wifi_station_stats` + `wifi_station_get_stats()`；
- `probe.c` 删除函数内 `extern u32 ...`；
- driver 不再 include `net/`，`/proc/wifi` 不再显示 lwIP IP；
- 格式化仍在 `probe.c`，后续总线/OS 分离时可以再移到 `status.c`。

验收：`/proc/wifi` 字段完整；`ip addr` 显示 wl0；ping 5/5。

### Station 分解（已完成）

- `station/station.c`：状态、TX helper、RX 分发、`wifi_station_start/get_stats`；
- `station/scan.c`：BSS 表、beacon/probe、信道；
- `station/join.c`：auth/assoc/deauth、VIF/port、connect；
- `station/eapol.c`：msg1..msg4、PTK/GTK、CAM key；
- `station/data.c`：CCMP TX、RX LLC、以太网重组；
- `station/stats.c`：计数器快照；
- `rtw89_adapter/probe.c` 只调 `wifi_station_start()`，不再扫描/连接。

验收：编译 + 上板 ping；diff 只移动代码，不改逻辑。

### 生命周期反转与配置

- `rtw89_adapter_probe()` 只做 `pci_probe` + `core_start`，不连接；
- 扫描/连接已从 probe 移到 `wifi_station_start()`；
- `net_init()` 先加 netif（link down），再 `wifi_station_connect(cfg)`；
- 加 `wifi_config`，从 `/etc/wifi.conf` 或编译期默认值读取；
- link-up 回调里 `netif_set_link_up()` + `dhcp_start()`；
- 加 `wifi_station_disconnect()`/重连。

验收：开机不连接也能进 shell；连接成功自动 DHCP；断线重连。

### Bus 与 OS 适配层分离

- `rtl8852be.c` 拆 `rk3588_pcie.c`/`probe.c`/`firmware.c`/`ids.c`；
- `linux_compat/include/rtw89_os.h` 拆 `types.h`/`skb.h`/`netdev.h`/`mac80211_types.h`；
- `linux_compat/linux_compat.c` 拆 `os_mem.c`/`os_pci.c`/`os_dma.c`/`os_skb.c`/`os_fw.c`；
- `hci.c` 的 smoke test 移到 `debug.c` 或删除；
- `stubs.c` 已拆为 `mac80211/mac80211_*.c`；后续再修正帧分类原型。

验收：无行为变化；`make clean` + 三架构编译（WiFi 仅 aarch64）。

### 功能扩展

在生命周期反转后的 config/state 上做：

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
- 建议按 数据面边界→功能扩展 做**渐进式分层**：数据面解耦（数据面边界）和统计/状态（统计快照）
  已完成；下一步拆 MLME、改生命周期、拆总线/OS，最后加功能。
- 评价一个重构步骤的标准：**能单独编译、能上板 ping、失败能回滚**。
  任何需要同时改 MLME、netif、probe 的“大重构”都不做。
