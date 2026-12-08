# driver/wifi — WiFi 驱动（8852BE / rtw89）

`rtw89/` 是上游 Linux 6.2.15 的 8852B 子集（BSD-3-Clause，未修改）。
本目录其余部分负责把它接到 Avatar OS，并在上面实现 station/WPA2。

## 1. 目录布局与分层

```text
driver/wifi/
├── rtl8852be.c              # 板级入口：iATU / BAR2 重定位 / 固件头 / 可见性探测
├── probe.c                  # rtw89_pci_probe -> core_start -> wifi_station_start 编排
├── rtw8852be_info.c         # 8852BE chip/bus 描述体（无 Linux 入口）
├── wifi_log.h               # /proc dump 累积器（wifi_dump_*）
├── wifi_pci_cfg.h           # config 窗口 8/16/32-bit 访问（板级 + shim 共用）
│
├── station/                 # 自研 802.11 STA —— 不碰 PCIe / BAR / 描述符
│   ├── station.c            #   状态、TX 服务、RX 分发、数据面入口
│   ├── scan.c               #   BSS 表、beacon/probe 解析、信道设置
│   ├── join.c               #   auth/assoc/deauth、vif/port、connect 编排
│   ├── eapol.c              #   WPA2-PSK 4-way、PTK/GTK 安装
│   ├── data.c               #   CCMP TX、RX LLC 解包、交给网络栈
│   ├── frame.c              #   802.11 帧头 / LLC-SNAP 构造（纯字节操作）
│   ├── stats.c              #   计数器所有者 + /proc 快照
│   ├── config.c             #   /boot/wifi.conf、/etc/wifi.conf
│   └── station_internal.h   #   私有状态（g_mlme_stats / g_mlme_target）与原型
│
├── security/                # WPA2-PSK 密码学（硬件无关）
├── mac80211/                # rtw89 -> station 的兼容桥（rx / tx / compat）
├── rtw89_adapter/           # OS 适配 + Linux API shim
│   ├── adapter.h            #   板级驱动 <-> 适配层的唯一接口
│   ├── hci.c                #   MMIO、hci_ops、smoke test
│   ├── linux_compat.c       #   时间/随机数/内存/hw 分配/固件/空桩
│   ├── compat_pci.c         #   PCI config、生命周期、BAR、IRQ 向量
│   ├── compat_dma.c         #   DMA 恒等区分配器 + mask/cache
│   ├── compat_dma.h         #   分配器与 skb 共享的对齐粒度
│   ├── compat_skb.c         #   sk_buff 最小实现
│   └── include/             #   linux/、net/mac80211.h
│       ├── rtw89_os.h       #   umbrella：include 子头 + 余下的对象/原型
│       ├── rtw89_types.h    #   标量类型/属性/位宏/字节序
│       ├── rtw89_noop.h     #   语义不完整的空实现（含审计表）
│       └── vendor.h         #   一次 include vendored 头（core/reg/pci/...）；
│                            #   只压掉上游风格的未用参数/变量警告
└── rtw89/                   # vendored（Linux 6.2.15 的 8852B 子集），保持不动
```

依赖方向（箭头 = 调用/数据流）：

```text
              net/lwip_port/netif_wifi.c
                   │ eth frame              ▲ eth frame
                   ▼                        │
      ┌──────────────── station/ ─────────────────┐
      │ frame  scan  join  eapol  data  stats      │  802.11 语义 / WPA2 / BSS
      └──────┬────────────────────────────▲───────┘
             │ tx_request(desc_info)      │ ieee80211_rx_napi
             ▼                            │
      ┌──────────── rtw89/（vendored）─────────────┐
      │ core  fw  mac  phy  pci  cam  efuse  ... │  desc / TX-RX 环 / FWDL
      └──────┬────────────────────────────▲───────┘
             │ hci.ops                    │ napi_poll
             ▼                            │
      ┌──────── rtw89_adapter/ ────────────────────┐
      │ hci.c  compat_{pci,dma,skb}.c  linux_compat│  MMIO / skb / DMA / PCI
      └──────┬────────────────────────────▲───────┘
             │ BAR2 MMIO 0xf2200000      │ DMA 环
             ▼                            │
          RTL8852BE  (RF -> BB -> MAC -> PCIe)
```

四条边界规则：

1. **只有 `rtl8852be.c` 碰 config 窗口和 BAR**；`station/` 里出现寄存器地址
   就说明分层破了。
2. `rtw89_adapter/` 只做“Linux 语义 → Avatar 语义”的转换，不承载 802.11
   策略；策略在 `station/`。
3. `rtw89/` 保持上游原样。要改行为只能在 adapter 里包一层，或者在
   station 里自己构造帧（现在的 TX 就是后者）。
4. 对外只暴露两个头：控制面 `driver/wifi_station.h`，数据面
   `driver/wifi_data_path.h`。`station_internal.h` 不出这个目录。

`station/` 目前仍 include rtw89 的类型/头（`struct rtw89_dev`、H2C API），
这是已知的下一层解耦点：将来用 `wifi_hw_ops` 把这几个调用收成函数表。

## 2. 依赖面（对收编子集的实测统计）

| API 面 | 出现次数 | 主要文件 | 处理方式 |
|---|---|---|---|
| `ieee80211_*` | 393 | core.c (155), fw/mac/phy | `net/mac80211.h` 最小 shim + 用自研 MLME 替换 |
| `skb_*` / `sk_buff` | 244 | fw.c (239) | 最小 skb 实现（head/data/tail/end/len/next + queue） |
| `pci_*` | 770 | pci.c | `linux/pci.h` shim，落到 `rtw89_adapter/compat_pci.c` |
| `dma_*` | 343 | pci.c, fw.c | 恒等 DMA 区 + cache clean/invalidate |
| `debugfs` | 178 | core.c, mac.c, phy.c | 空实现（`debugfs_create_*` 返回 NULL） |
| `read_poll_timeout` | 58 | mac.c, pci.c | 用 `timer_delay_us` 的轮询循环实现 |
| `work_struct` / `delayed_work` | 69 | core.c, phy.c | 全局 work 队列，在 net-poll 里 drain |
| `completion` | 29 | fw.c, pci.c | 最小 completion（task_block/wake） |
| `mutex` / `spin_lock` | 162 | 全树 | 映射到 Avatar 的 mutex/spinlock |
| `module_param` / `MODULE_*` | 24 | pci.c | 空宏；参数改成编译期常量 |

> 统计命令（在 `../rtw89/` 下）：
> `grep -rho 'ieee80211_' --include=*.c --include=*.h . | wc -l` 等。

## 3. 先编哪三个文件

1. `pci.c` —— 依赖最少，跑通就能验证 PCI/DMA/中断 shim；
2. `fw.c` —— skb + completion + firmware 加载，是 M1 的核心；
3. `efuse.c` + `rtw8852b.c` —— chip info，纯寄存器/表。

`core.c`、`mac.c`、`phy.c` 放后面：它们把 mac80211 当门面，等
`net/mac80211.h` shim 稳定后再接。

## 4. 约束

- 编译顺序/宏定义由 `driver/wifi/drivers.mk` 管；不要改 `../rtw89/`。
- `include/rtw89_os.h` 的空实现按“调试/RCU/模块/workqueue/IRQ/devm/
  completion”分组，每组上方注释说明为什么可以 no-op；统一用
  `RTW89_NOOP()` 表示空动作，不要每个宏各写一遍 `do { } while (0)`。
- 本目录 `.c/.h` 以及 `rtw89_adapter/` 的 `.c` 统一用 `uint8_t/uint16_t/uint32_t/
  uint64_t` 和 `int8_t..int64_t`；`u8/u32/s64` 只允许出现在 `rtw89_adapter/include/`
  的 Linux shim 头里，作为上游代码的兼容类型。
- 每个 shim 函数上写清楚语义差异（尤其是 `spin_lock_bh`、`GFP_ATOMIC`、
  `dma_alloc_coherent` 的 cache 属性）。
- 任何"先返回 0"的桩必须在 `docs/wifi/RTL8852BE.md` 的风险清单里登记，
  避免以后把它当成已实现。
- 上游文件里的 `rtw89_info/rtw89_warn` 走 `dev_*`；shim 里映射到
  `KLOG_DRIVER/KLOG_WARN`，不要直接 printk。

## 编译状态（2026-12-06，M1b）

用 `tools/rtw89_syntax.sh` 检查（内核工具链 + 本目录 include）：

```
efuse.c      OK        pci.c        OK        fw.c         OK
mac.c        OK        rtw8852b.c   OK
```

上游 19 个 `.c` 的完整情况：

| 文件 | error | 说明 |
|---|---|---|
| debug/efuse/fw/mac/pci/ps/rtw8852b/rtw8852b_rfk*/table*/ser | 0 | 头文件/寄存器/固件/MAC 主体已可解析 |
| coex.c / rtw8852be.c | 1 | 常量/入口宏，M1c 处理 |
| chan.c | 5 | mac80211 信道上下文 |
| cam.c | 13 | mac80211 key/cipher 常量 |
| regd.c / sar.c | 14 | 法规/功率相关，可先裁剪 |
| phy.c | 44 | RF/BB，M2 再补 |
| core.c | 275 | vif/sta/tx/rx，M3 再补；FWDL 不需要 |

`core.h`、`mac.h`、`pci.h`、`fw.h` 这些公共头已经能解析，说明
`struct rtw89_dev` / `struct ieee80211_*` 的占位类型基本够用。剩下的
都是 mac80211/cfg80211 的常量和小字段，按 error 逐个补即可。

## 运行期（M1c，2026-12-06）

`hci.c` 已经实现第一版运行期函数并编进内核：

- `readl/writel/readb/writeb/readw/writew` → 项目 `mmio.h`；
- `os_kmalloc/os_kzalloc/os_kfree/os_vmalloc/os_vfree` → 内核 `kmalloc`；
- 一个最小 `struct rtw89_hci_ops`，把上游的 `rtw89_read32()` 内联函数
  接到 BAR2（0xf2200000）。

真机 `/proc/wifi`：

```
pci: 10ec:b852 bus=0x20 bar2=0xf2200000 link=1 ltssm=0x00030011
fw: /lib/firmware/rtw89/rtw8852b_fw.bin size=1035232 mfw=1 nr=4 normal=2
port: smoke=1 iso=0x51dcfee1 cfg1=0x0c491d3d
stage: M0 (firmware not downloaded)
```

`iso/cfg1` 是 `R_AX_SYS_ISO_CTRL / R_AX_SYS_CFG1`，非 0xffffffff，说明
**上游 rtw89 的 `struct rtw89_dev` + `hci.ops` + `rtw89_read32` 这条路径
在 Avatar 内核里真的跑起来了**，不只是语法通过。

下一步：把 `pci.c` 的 TX/RX BD 环、`mac.c` 的 power-on/DMAC pre-init、
`fw.c` 的 H2C/FWDL 接进来；PCI/DMA/skb 运行期函数按链接错误逐个补。

### core.c / phy.c 已 0 error（2026-12-06）

补完 `ieee80211_mgmt`、`ieee80211_hw_set()`、`for_each_set_bit()`/
bitmap、HE/VHT/HT capability 位、`ip_hdr/udp_hdr/htons`、rate_info、
chanctx、key flags 后：

```
19 个 .c 里 17 个 0 error；只有 regd.c(14) 和 sar.c(13) 没补
（法规/功率特性，FWDL/MAC 路径不需要，暂不纳入门禁）
```

`tools/rtw89_syntax.sh` 的默认门禁已经扩到 17 个文件（排除 regd/sar）。

> ⚠️ 改 `rtw89_adapter/include/` 下的任何 shim 头之后要 `make clean`：本项目不跟踪
> 头文件依赖（见根 Makefile 末尾），`struct rtw89_dev` 的布局变了但
> `rt.o` 不重编的话，运行期会出现"寄存器地址对、结构体字段错"的幽灵 bug。

## 链接状态（2026-12-06，M1c-3）

16 个上游 `.c` 已经真正编进内核并链接成功（289 个 `rtw89_*` 符号），
kernel 从 782 KB 长到 1.36 MB；真机启动正常，`/proc/wifi` 的
`port: smoke=1 iso=0x51dcfee1 cfg1=0x0c491d3d` 与之前一致。

运行期实现（`rtw89_adapter/linux_compat.c` + `compat_pci.c` / `compat_dma.c` / `compat_skb.c`）：

| 类别 | 实现 |
|---|---|
| PCI | config dword/byte 读写（0xf2000000 窗口）、iomap（BAR2）、enable/master/regions、pcie cap 桩 |
| DMA | 恒等区 0xED000000（4 MiB）bump 分配、map/unmap、cache clean/invalidate |
| skb | alloc/dev_alloc/kfree、put/push/pull/reserve/put_data、copy、queue |
| firmware | `request_firmware_nowait` 同步读 `/lib/firmware`、partial-into-buf、release |
| 边角 | ktime/random/napi/bh/completion/seq_file |

`mac80211_compat.c` 里是 cfg80211/帧分类/生命周期/队列占位和信道频率；
`mac80211_rx.c` 只把 RX 交给自研 MLME 并释放 skb；`mac80211_tx.c` 只处理
TX 完成释放。`stubs.c` 已删除，避免“真实现也叫 stub”的误导。

**下一步**：实现一个最小 `ieee80211_alloc_hw`（真实分配 hw+priv），
用 `rtw89_pci_probe` 走 `rtw89_core_init → chip_info_setup → pci_basic_cfg
→ mac_partial_init → FWDL`；或者绕开 probe，自己填 `rtw89_dev` 后直接调
`rtw89_mac_partial_init()`。

## M1 达成：固件下载成功（2026-12-06）

真机 `/proc/wifi`：

```
pci: 10ec:b852 bus=0x20 bar2=0xf2200000 link=1 ltssm=0x00030011
fw: /lib/firmware/rtw89/rtw8852b_fw.bin size=1035232 mfw=1 nr=4 normal=2
port: smoke=1 iso=0x51dcfee1 cfg1=0x0c491d3d
probe: rc=0 chip_id=0x1 cv=1 efuse=1
stage: M1 (fw downloaded, efuse read)
```

`rtw89_pci_probe()` 全程跑通：`core_init → pci claim/setup → chip_info_setup
→ mac_partial_init → FWDL 0.27.32.1 → efuse 读取`，`chip_id=0x1`（8852B）、
`cv=1`（CA）、`rfe_type=1`。

### 这一阶段真踩的三个坑

1. **隐式声明截断指针**：`dma_alloc_coherent`/`pci_iomap`/`dma_map_single`
   没有原型，调用点按 `int` 处理，0xffff0000ed000000 被符号扩展成
   0xffffffffed000000，在 `rtw89_pci_probe+0x3a0` 翻译故障。
   所有返回指针/64-bit 的运行期函数都必须在 shim 里显式声明。
2. **FWDL "fw security fail"**：skb 数据缓冲原来用 kmalloc 的普通内存，
   设备读到的固件数据不对；改成从 0xED000000 恒等 DMA 区分配后通过。
3. **`my_vsnprintf` 收的是 va_list**，不是变参：在 `rtw89_adapter_status_dump`
   里直接当 printf 用，把参数当 va_list 解引用，导致整机 FD 耗尽、读
   `/proc/wifi` 挂死。当时加了一层 `va_list` 包装；现在统一收敛到
   `wifi_log.h` 的 `wifi_dump_printf()`（见 §1 的目录布局）。

## M2 达成：MAC/BB/RF 初始化 + HCI start（2026-12-06）

`rtw89_core_start()` 在真机返回 0：

```
probe: rc=0 chip_id=0x1 cv=1 efuse=1
start: rc=0
stage: M2 (MAC/BB/RF up)
```

覆盖 `rtw89_mac_init`（DMAC/DLE/HFC）→ `chip_disable/enable_bb_rf`
→ `phy_init_bb_reg/rf_reg` → `phy_dm_init` → `rtw89_hci_start`。

### 新增的两个坑

1. **DMA 区是 Device 内存**：0xC0000000-0xFFFFFFFF 原本整块 Device，
   rtw89 的 H2C 头是 2 字节，CPU 写 0xED... 未对齐地址直接
   alignment fault。把 L1[3] 拆成 2 MB 块，只把 0xED000000-0xED7FFFFF
   改成 Normal Non-Cacheable（`PTE_NORMAL_NOCACHE`）。
2. **`spin_lock_irqsave` ABI 不一致**：Linux 传 flags 值，Avatar 传
   `&flags`。rtw89 直接把局部变量值当指针，`str` 到 NULL，
   `rtw89_pci_enable_intr_lock+0x48` 非法异常。shim 包了一层
   `spin_lock_irqsave(l, &(flags))`。

## M2b 达成：收到真实 beacon（2026-12-06）

真机 `/proc/wifi`：

```
probe: rc=0 chip_id=0x1 cv=1 efuse=1
start: rc=0
rx: frames=93 beacons=64 bssid=34:29:12:a5:e7:76
stage: M2b (beacon rx)
```

启动时在 ch1/6/11/36/149 各停 300ms，日志里拿到邻居 AP：

```
first beacon: bssid=14:00:7d:5e:09:b7 ssid=ChinaNet-TN6L
ch1 +13, ch6 +8, ch11 +12, ch36 +21, ch149 +9
```

说明整条 RX 链路（RF → BB → MAC → PCIe RX BD 环 → rtw89_core_rx →
我们的 `ieee80211_rx_napi`）已经通了。

### 关键修复

1. **RX filter 把 beacon 丢了**：默认 `DEFAULT_AX_RX_FLTR` 带
   `B_AX_A_BCN_CHK_EN`，未关联时按 BSSID 校验后丢弃。扫描时清掉该位
   并打开 `B_AX_SNIFFER_MODE`。
2. **chandef 空指针**：`rtw89_core_update_rx_status()` 会解引用
   `chandef->chan`；只设置 `hal.sub[].chan` 不够，还要
   `rtw89_config_entity_chandef()` 配一个 `ieee80211_channel`。
3. 频道切换后要跑 `rtw89_chip_rfk_channel()`（IQK/DCK/TSSI），否则
   RF 没校准、收不到包。

## M3 达成：自研 scan/auth/assoc（2026-12-06）

真机 `/proc/wifi`：

```
mlme: auth=1 assoc=1 aid=3 bssid=60:83:e2:8f:aa:a1 ssid=yeteng-AAA1
stage: M3 (associated)
```

串口日志：

```
[mlme] AP 50:92:6a:f6:4d:3e ch1 ssid=Xiaomi_934F rsn=20
[mlme] connecting to yeteng-AAA1 (60:83:e2:8f:aa:a1) ch6 rsn=20
[mlme] auth tx -> 0
[mlme] auth response: status=0
[mlme] assoc tx -> 0
[mlme] assoc response: status=0 aid=3
[mlme] ASSOCIATED aid=3 ssid=yeteng-AAA1
```

- `../station/scan.c`（原 `mlme.c`）：AP 表（beacon/probe response 解析 SSID/DS/RSN）、
  probe request、open auth、assoc request（带 AP 的 RSN IE）。
- TX 路径：手工填 `struct rtw89_core_tx_request`（qsel=B0_MGMT、
  CCK1/OFDM6、WD page），`rtw89_hci_tx_write` + `kick_off`。
- 之前 `probe request on ch6 -> 0` 后收到 `first probe response!`，
  证明 TX 环和 ACK 路径也通了。

**下一步（M4）**：WPA2-PSK 4-way——用 assoc 时拿到的 RSN IE 做
PBKDF2/PTK，收 EAPOL-Key，发 msg2/msg4，最后装 CCMP key。

## M4 达成：WPA2-PSK 4-way + CCMP 双向通信（2026-12-06）

真机 `cat /proc/wifi`：

```
wpa: state=4 msg2_tx=1 msg3_rx=1 msg4_tx=1 mic_ok=1 mic_bad=0
data: to_me=4 protected=2 llc_ok=11 llc_bad=0
stage: M4 (4-way done, CCMP data ok)
```

串口证据（yeteng-AAA1）：

```
[mlme] msg1: key_info=0x008a replay=1 -> msg2 tx=0
[mlme] GTK KDE: idx=1 len=16
[mlme] install PTK key idx=0 len=16 -> 0 hw_idx=0
[mlme] install GTK key idx=1 len=16 -> 0 hw_idx=2
[mlme] msg3: key_info=0x13ca replay=2 -> msg4 tx=0
[mlme] 4-way: state=4 msg1=1 msg2_tx=1 msg3_rx=1 mic_ok=1 mic_bad=0 msg4_tx=1
[mlme] encrypted ARP probe tx -> 0 (sec_cam=0 keyid=0)
[mlme] ARP: op=2 sha=ac:00:33:aa:96:33 spa=192.168.100.1 tpa=192.168.100.50
[mlme] encrypted DHCP discover tx -> 0 xid=0x7485a9ad
[mlme] IPv4: 192.168.1.1 -> 255.255.255.255 proto=17 len=302
[mlme] UDP: 67 -> 68 len=282
[mlme] DHCP: xid=0x7485a9ad
```

加密 ARP 得到回复、DHCP Discover 收到 192.168.1.1 的 Offer，证明
PTK/GTK 已经装进硬件 sec CAM，TX 加密被 AP 接受，RX 单播/组播
解密都正常。

实现文件：

| 文件 | 内容 |
|---|---|
| `../station/` | 最小 vif + `rtw89_mac_add_vif`、port/CAM H2C、4-way、CCMP TX、FromDS 解包（原 `mlme.c`，已拆） |
| `../security/wpa.c` | PBKDF2 / HMAC-SHA1 / PTK（按 hostap `sha1_prf` 的 label+0x00+data+counter 构造）、AES-128、RFC3394 unwrap |
| `../security/wpa.h` | WPA 密码学接口 |
| `rtw89_adapter/include/net/mac80211.h` | `ieee80211_key_conf.cipher` 改成 u32（u8 永远匹配不上 `WLAN_CIPHER_SUITE_CCMP`） |
| `rtw89_adapter/include/rtw89_os.h` | `find_next_zero_bit` / `skb_put_zero` / `atomic64_*` shim |

四个真机坑：① 地址 CAM/MAC port 没配 → 不 ACK 单播管理帧，
`rtw89_mac_add_vif()` 修好；② EAPOL key_info 是大端；③ RX 带 4 字节
FCS，EAPOL MIC 必须按 EAPOL length 截断；④ 8852B `hw_sec_hdr=false`，
主机要自己插 8 字节 CCMP 头（含单调递增 PN）。

### 偶发 assoc timeout（已修，2026-12-06）

`mlme_vif_add()` 的 role/join/cam H2C 是异步的。旧代码紧跟着就发
auth/assoc，固件还在切 MACID/port 状态时可能把 assoc request 丢掉，
表现为 auth 正常、`assoc tx -> 0` 但 AP 不回，1s 后超时；下次启动又正常。

修复：

- PMK 推导（~100ms）挪到 `mlme_vif_add()` 之后当 settle delay；
- auth response 后多等 40ms 再发 assoc；
- 最多 3 次 auth+assoc 重试；失败时 deauth(reason 3) + 重新 set_channel；
- 失败日志带 `rx/mgmt/assoc_rx/deauth` 增量。

连续 8 次冷启动 8/8 成功（`4-way: state=4`）。`/proc/wifi` 新增
`mgmt: rx=... auth_rx=... assoc_rx=... deauth_rx=...`。

## M5 达成：wl0 + lwIP + DHCP + ping（2026-12-06）

真机：

```
[net] wl0 mac=d0:39:57:60:e4:b1 mtu=1500
[net] wl0 up ip=192.168.1.200/255.255.255.0 gw=192.168.1.1
stage: M5 (wl0 up, DHCP)

ping -c 2 192.168.1.1  ->  2 packets transmitted, 2 received, 0% loss
wget http://192.168.1.1/  ->  4468 B HTML, 100%
```

- `net/lwip_port/netif_wifi.c`：wl0 的 netif/linkoutput/input，
  `net_init()` 加网卡并启动 DHCP，`net_poll_once()` 每轮非阻塞轮询
  WiFi RX。
- `../station/data.c`（原 `mlme.c`）：`rtw89_mlme_send_eth()` 组 802.11 ToDS + CCMP；
  RX 只把本 BSS 的 FromDS IPv4/ARP 帧剥成以太网帧交给 lwIP。
- lwIP：`LWIP_DHCP 1`，编入 `dhcp.c`，关 ACD。
- **DMA 泄漏修复**：`alloc_skb()` 的 0xED000000 恒等区原来是 bump
  分配且 `kfree_skb()` 不归还 DMA 数据，`ieee80211_tx_status_ni()`
  还是空桩；跑几个包后 `alloc_skb()` 返回 NULL（`tx eth ERR -12`），
  ping 的 ARP 发不出去。现在 skb 记录 dma/dma_size、`kfree_skb()`
  归还，`dma_free_coherent()` 用带合并的 free list，TX 完成回调
  释放 skb。
- **RX buffer 减压**：`RTW89_PCI_RX_BUF_SIZE` 从上游的 11460 覆盖为
  **4096**（`pci.h` 的 `#ifndef` 守卫 + `drivers.mk -D`；STA 不做
  A-MPDU）。RX 环从 ~5.7 MB 降到 ~2 MB，8 MB 恒等区剩余 ~6 MB。
- **RX skb 泄漏**：`ieee80211_rx_napi` 桩原来只调 `wifi_station_rx_mgmt`，
  不释放 skb。RX 环每帧（含 beacon）分配 ~4 KB，几分钟耗尽 DMA 区，
  TX `alloc_skb` 返回 NULL（`tx eth ERR -12` / sendto ENOBUFS）。
  现在解析完 `kfree_skb(skb)`；60 次 1000 B ping + pip 下载后
  `tx_ok=135 tx_err=0`。

**下一步**：速率控制（现在固定 CCK1，RTT 40~100ms）、默认路由/
双网卡选择、TCP 吞吐、netlink 暴露 wl0。


## WiFi station 配置（2026-12-07）

上电连接哪个 AP 不再写死在代码里。`driver/wifi/station/config.c` 在
`wifi_station_start()` 里读取：

1. `/boot/wifi.conf`（FAT boot 分区 p1，插到 Windows 上直接编辑）
2. `/etc/wifi.conf`（rootfs 回退，SSH 可改；`/boot` 缺字段时补齐）

```ini
# /boot/wifi.conf（SD 卡 p1 根目录，Windows 记事本可编辑）
ssid=yeteng-AAA1
psk=1234567890
```

- SSID 1..32 字节，PSK 8..63 字节（WPA2 passphrase）；`#` 开头是注释。
- 只会连配置里的 SSID；扫描不到就直接报错，**不会**退而求其次连别的 AP。
- 改完重启生效。Windows 记事本保存的 CRLF 和 UTF-8 BOM 解析器都能处理。
- 构建 rootfs 时也可以传 `WIFI_SSID='...' WIFI_PSK='...'` 写进
  `/etc/wifi.conf`（FAT 文件缺失时的回退）。
- 固件里不再包含 SSID/PSK；`strings kernel.bin | grep yeteng` 应为 0。

## 架构审计

当前分层的详细分析、目标结构和 “数据面边界 → 统计快照 → Station 分解 → 生命周期反转 → Bus/OS 分离 → 功能扩展”的迁移计划见
[`docs/wifi/ARCHITECTURE.md`](../../../docs/wifi/ARCHITECTURE.md)。

## 边角符号审计（rtw89_adapter/linux_compat.c，PCI/DMA/skb 见 compat_*.c）

这些不是可选符号：用 `nm -u build/<p>/driver/*.o` 可以看到它们都被
编译进来的上游对象引用，删掉会直接 `undefined reference`。

| 符号 | 引用者 | 当前语义 | 日志 |
|---|---|---|---|
| `local_bh_disable/enable` | core, pci, ps | Avatar 没有 softirq/BH，no-op 正确 | 热路径，不打 |
| `napi_complete_done` | pci | RX 由 net-poll 手动轮询，返回 1 | 热路径，不打 |
| `napi_synchronize` | core, pci | 没有异步 NAPI，no-op | DEBUG_ONCE |
| `synchronize_irq` | pci | 没有注册 IRQ，no-op | DEBUG_ONCE |
| `complete_all` | fw | 最小 completion，`done=1` | 无（真实现） |
| `wait_for_completion_timeout` | core | **未实现等待**，立即返回 1 | **WARN_ONCE** |
| `cancel_delayed_work` | coex, core, ser | delayed work 未实现，返回 false | DEBUG_ONCE |
| `vzalloc` | ser | `os_kzalloc`，真分配 | 无（真实现） |
| `init_dummy_netdev` | core | dummy netdev，no-op | DEBUG_ONCE |
| `dev_coredumpv` | ser | 无 coredump 后端，丢弃 | **WARN_ONCE** |
| `seq_printf/seq_puts` | coex | debugfs 未实现，no-op | DEBUG_ONCE |

`wait_for_completion_timeout` 是唯一需要持续盯的：如果启动日志出现
`stub: wait_for_completion_timeout`，说明 H2C/固件路径真的在等 completion，
需要把它改成真正的等待/ACK 轮询，而不是继续靠“立即成功”。

IRQ 仍然没接；`synchronize_irq`/`napi_synchronize` 的 no-op 只在
polling 模式成立，等以后加 IRQ 时必须替换。
