# RTL8852BE WiFi 驱动（RK3588 / OrangePi 5 Plus）实现方案

本文是 **RTL8852BE (PCIe WiFi 6)** 在 Avatar OS 上的实现路线图。
它不是"照着 Linux 驱动抄一遍"就能完成的模块：这颗芯片的固件下载、
RF/efuse 校准、Coex 初始化有十几万行 vendor 代码不可裁，而我们的内核
没有 Linux 的 mac80211/cfg80211/skb/netdev 基础设施。所以先说结论，再说
分阶段计划。

---

## 0. 结论（TL;DR）

1. **硬件路径已确认**：OrangePi 5 Plus 的 M.2 E-key 插槽接在
   `pcie2x1l0`（`pcie@fe170000`，PCI domain 2，root bus 0x20）上。
   U-Boot 的 `pci enum` 已经完成 link training 和 BAR 分配，内核**不需要**
   重新初始化 RK3588 PCIe 控制器/PHY。
2. **地址窗口落在内核现有 4 GiB 设备映射内**：config `0xf2000000`、
   mem32 `0xf2200000`、APB `0xfe170000` 都在 `0xC0000000-0xFFFFFFFF`
   这一段（`kernel/mm/aarch64/vm_early.c` 映射为 Device memory）。
   所以 M0/M1 不需要改页表；只有 BAR 落到 64 位窗口（`0x9_80000000`）
   时才需要动态映射。
3. **参考实现有两条路，先做许可证决策**：
   - Realtek out-of-tree `rtl8852be`：自带完整 STA MLME/CCMP，但
     **GPL（文件头是 GPL-2.0，仓库根 LICENSE 是 GPLv3）**，与本项目
     MIT 不兼容（混编后整个内核二进制变成 GPL）。
   - mainline `rtw89`：**全部 31 个 `.c` 都是 `GPL-2.0 OR BSD-3-Clause`**，
     可以按 BSD-3-Clause 收编进 MIT 项目；但它是 mac80211 驱动，
     没有 MLME，需要自己写扫描/关联/WPA2（约 5–7k 行）。
   **已定：走 BSD 的 rtw89 硬件层 + 自研 MLME**（2026-12）。如果以后
   接受 GPL，vendor 路线能省掉 802.11 管理面，但仍然是 15–20 万行。
4. **自研的协议代码量取决于路线**：
   - vendor 路线：只缺 WPA2-PSK 4-way handshake（vendor 把它留给
     用户态 wpa_supplicant），约 1.5–2k 行；
   - rtw89/BSD 路线：除了 4-way，还要自己写扫描/认证/关联/发送调度，
     约 5–7k 行。
5. **真实工作量 4–8 人月**（主体裁到 ~15–20 万行 + 5–7k 行 shim）。
   风险不在 802.11 状态机，而在 FWDL 之后的 RF 校准、efuse、cache 一致性。
6. **M0 已在真机通过**：内核能看到 `10ec:b852`、BAR2 改到 `0xf2200000`
   并能读寄存器，link 在 L0。细节和三个上板才现形的坑见 §4 M0。

---

## 1. 硬件事实

### 1.1 拓扑

```
RK3588
 ├─ pcie3x4  (fe150000, cfg 0xf0000000, bus 00) → M.2 M-key (NVMe)      [okay]
 ├─ pcie3x2  (fe160000, cfg 0xf1000000, bus 10) → 未用                  [disabled]
 ├─ pcie2x1l0(fe170000, cfg 0xf2000000, bus 20) → M.2 E-key  WiFi      [okay]
 ├─ pcie2x1l1(fe180000, cfg 0xf3000000, bus 30) → RTL8125 2.5G 网口    [okay]
 └─ pcie2x1l2(fe190000, cfg 0xf4000000, bus 40) → 未用（或第二网口）    [okay]
```

- 板级 DTS：`/home/ajax/Desktop/Project/rk3588/testos-reflector/tools/orangepi5/rk3588-orangepi-5-plus.dts`
  - `pcie@fe170000`：L10366 起，`status = "okay"`，`reset-gpios = <gpio4 RK_PA5>`，
    `vpcie3v3-supply = <vcc3v3_pcie2x1l0>`（使能脚 **GPIO2_C5**，高有效，
    50 ms 上电延时）。
  - `pcie@fe180000`：L4605 起，RTL8125；其 I/O BAR `0xf3100000` 和
    64-bit mem `0x9c0100000` 与 `driver/eth/r8169.c` 的注释吻合。
- 主线 U-Boot `pci enum` 会做 LTSSM + pciauto（`CONFIG_PCI_PNP` 默认 y），
  **会给设备分配 BAR**；内核只读 config space 就能拿到 BAR 地址。
- 8852BE 的 PCI ID：`10ec:b852`（兼容 `10ec:b85b`）。
- 外部条件（OPI5+）：
  - 3.3V：GPIO2_C5（vendor DTS 的 `vcc3v3_pcie2x1l0`）；
  - PERST#：GPIO4_A5；
  - W_DISABLE#：GPIO0_C4（极性待实测）；
  - 100 MHz refclk：SoC combphy 提供；
  - 32.768 kHz LPO：DTS 没有主机侧供给，**推断模组自带**（待实测）。

### 1.2 五个控制器的关键地址

| 控制器 | APB (`reg` 第 1 段) | config/ECAM | I/O 窗口 | mem32 窗口 | 64-bit mem 窗口 | bus |
|---|---|---|---|---|---|---|
| pcie3x4 | 0xfe150000 | 0xf0000000 | 0xf0100000 | 0xf0200000 | 0x9_00000000 | 00 |
| pcie3x2 | 0xfe160000 | 0xf1000000 | 0xf1100000 | 0xf1200000 | 0x9_40000000 | 10 |
| **pcie2x1l0** | **0xfe170000** | **0xf2000000** | 0xf2100000 | **0xf2200000** | 0x9_80000000 | **20** |
| pcie2x1l1 | 0xfe180000 | 0xf3000000 | 0xf3100000 | 0xf3200000 | 0x9_c0000000 | 30 |
| pcie2x1l2 | 0xfe190000 | 0xf4000000 | 0xf4100000 | 0xf4200000 | 0xa_00000000 | 40 |

> DWC 的 DBI/ATU 寄存器在 `0xa_40X00000`（>4 GiB），当前内核没有映射。
> M0 依赖 "U-Boot 枚举完以后 iATU 仍指向 bus 0x20/dev 0/fn 0" 这个事实；
> 如果 M0 读不到 ID，M0b 再实现 DBI 动态映射 + 自己编程 iATU。

### 1.3 固件

| 来源 | 文件名 | 大小 | 加载方式 |
|---|---|---|---|
| mainline rtw89 | `rtw89/rtw8852b_fw-1.bin`（回退 `-0`） | 1,245,944 B | `request_firmware` |
| vendor rtl8852be | 无文件，`hal8852b_fw_u1.c` 里的 u32 数组 | 源码 98,850 行 | 编译进 .ko/内核 |
| 本机 | `/lib/firmware/rtw89/rtw8852b_fw-1.bin.zst` | 已存在 | zstd 解压后可用 |

**建议**：固件用 `.incbin` 编进内核镜像（或放在 `/.firmware/` 由 `fs` 读），
避免依赖 rootfs 布局；vendor 的固件格式与 rtw89 不同，只能二选一。

---

## 2. 现有基础与缺口

已有：
- lwIP + `netdev_t` 单网卡抽象（`net/netdev.c`）；
- 驱动框架（`DRIVER_ENTRY` + 6 个 phase）；
- RK3588 PCIe 设备**直接 MMIO** 访问的先例（`driver/eth/r8169.c`）；
- 4 GiB 设备映射覆盖 WiFi 的 config/mem32/APB 窗口；
- 动态 MMIO 映射 API（`mm_vm_map_pages(..., VM_PERM_KERNEL_MMIO)`，可用于 >4 GiB BAR）。

缺口（按重要性）：
1. 没有 PCIe config space 枚举/资源管理（M0 直接读固定窗口绕过）；
2. `netdev_t` 只支持一个设备，`net_init()` 只建一个 lwIP netif
   （WiFi 上线后要么切换默认网卡，要么支持双 netif）；
3. 没有 Linux 内核 API shim（skb、workqueue、tasklet、timer、PCI core…）；
4. 没有 WPA2 supplicant；
5. 没有 DHCP client（`lwipopts.h` 里 `LWIP_DHCP 0`）。

---

## 3. 方案选择

| 方案 | 内容 | 代价 | 结论 |
|---|---|---|---|
| **A. 移植 vendor 驱动（GPL）** | 裁掉 USB/SDIO/BT/AP/P2P，把 `os_dep` 换成 Avatar shim | 4–8 人月 | 协议面最省，但 GPL 传染；只在接受 GPL 时选 |
| **B. 移植 rtw89 硬件层（BSD）** | 只取 pci/fw/mac/phy/efuse/表，自己写 MLME+supplicant | 5–8 人月 | **✅ 已选定**：许可证干净，硬件层可收编 |
| C. 只借 vendor 的 FWDL+HAL，自写 MLME | 保留 `hal_g6` 的 fwdl/mac/bb/rf，删掉 `rtw_mlme*` | 2–3 人月，协议代码全自研 | 备选，风险更大 |
| D. Linux guest 直通 + virtio-net 回灌 | guest 跑 vendor 驱动，宿主 lwIP 走 NAT | 1–2 周（若 DMA 可行） | 快速验证的捷径，不是原生驱动 |

选 A。C 只有在对 vendor 代码质量无法忍受时才考虑；D 可作为"先让板子
上网"的临时手段，但需要先解决 PCIe 设备 DMA 的 IPA==PA 问题。

---

## 4. 分阶段计划

### M0 — PCIe 可见性 ✅ 已在真机通过（2026-12-06）
- 读 `APB+0x300` LTSSM 状态；
- 读 `0xf2000000` 的 config header，匹配 `10ec:b852/b85b`；
- 解析 BAR0（32/64 位、I/O 还是 mem）、capability 链（MSI/MSI-X/PM/PCIe）；
- 使能 memory space + bus master，读 BAR0 前几个寄存器确认能访问；
- 打一行 INFO：设备是否可见、BAR 地址、link 状态。

**实测结果（OrangePi 5 Plus，M.2 E-key RTL8852BE）**：

```
[WARN] [rtl8852be] BAR0 is I/O (addr=0xf2100000); 8852BE expects a memory BAR0
[INFO] [rtl8852be] visible: 10ec:b852 bus=0x20 bar2=0xf2200000 link=L0 msix=0 msi=1
```

过程中发现并修掉的三个坑（都在真机上现形，QEMU 测不出来）：

1. **`TCR_EL1.IPS` 是 32-bit**：任何 >4 GiB 的页表映射都会触发
   level-1 translation fault。RK3588 PCIe DBI 在 `0xa_40000000`（41 GiB），
   第一次访问就 `EC=0x25 ESR=0x96000001 FAR=0xffff000a40800000`。
   修法：`TCR_EL1` 增加 `TCR_IPS(2)`（40-bit），见
   `include/arch/aarch64/tcr.h`。
2. **U-Boot 不保留 iATU 指向**：枚举完以后 region 0 读 config 是
   `0xffffffff`。修法：内核自己编程 iATU region 0（DBI `0xa40800000`
   + `0x300000`），并把 `0xa_40000000` 起 1 GiB 映射进内核页表
   （`kernel/mm/aarch64/vm_early.c`）。
3. **U-Boot 把 BAR2 分到 `0x40100000`（内核 RAM 里！）**：`pciauto` 用
   通用 sysmem 池，不按 DT 的 `ranges`。直接访问会和内核 .bss 重叠。
   修法：驱动把 BAR2 改写到 `pcie2x1l0` 的 mem32 窗口 `0xf2200000`
   （在已有 4 GiB 设备映射内），再打开 memory decode + bus master。

另外两条实测事实：
- 8852BE 的 **BAR0 是 I/O**（`0xf2100001`，256 B），**BAR2 才是 64 位
  memory BAR**（1 MiB）。rtw89 也是用 BAR2（`rtw89_pci_setup_mapping`），
  M1 不要照搬"BAR0 = 寄存器"的直觉。
- U-Boot 的 bus 编号会变：手动 `pci enum` 时 8852BE 在 bus 6，
  正常冷启动时在 bus 0x20（DT bus-range）。驱动现在按
  `10ec:b852/b85b` 全 bus 扫描，不依赖 `platform.conf` 的 hint。

**验收**：串口出现
`[rtl8852be] visible: 10ec:b852 bus=0x.. bar2=0xf2200000 link=L0`。

### M1 — 源码收编 + 固件下载 + 芯片启动（2–4 周，进行中）

**已完成（2026-12-06）**：

- 固件版本问题查清：本机 2026 年的 `rtw8852b_fw-1.bin` 是 **MFW type=5**，
  6.2.15 驱动的 `enum rtw89_fw_type` 里 `RTW89_FW_NORMAL = 1`，选不中。
  正确的配套版本是 **linux-firmware 2023-02-10 的 `rtw8852b_fw.bin`**
  （1,035,232 B，MFW nr=4，normal=2，type=1，ver 0.27.32.1），
  下载：
  ```bash
  curl -sSL -o rtw8852b_fw.bin \
    "https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git/plain/rtw89/rtw8852b_fw.bin?h=20230210"
  ```
  放到板子 `/lib/firmware/rtw89/rtw8852b_fw.bin`。
- 驱动侧已实现 MFW/legacy 头解析（`driver/wifi/rtl8852be.c` 的
  `rtl8852be_fw_probe`），并通过 **`/proc/wifi`** 暴露状态。
  真机实测：
  ```
  pci: 10ec:b852 bus=0x20 bar2=0xf2200000 link=1 ltssm=0x00030011
  fw: /lib/firmware/rtw89/rtw8852b_fw.bin size=1035232 mfw=1 nr=4 normal=2 ver=0.0.0.0
  stage: M0 (firmware not downloaded)
  ```
  `/proc/wifi` 是 `fs/pseudofs/pseudofs.c` 里的 weak 符号 + 驱动强符号，
  没编 WiFi 驱动时文件为空；串口丢字符时用 SSH `cat /proc/wifi`。

**兼容层（M1b）已完成第一版**：`driver/wifi/linux_compat/include` 提供
Linux 类型/宏/list/skb/PCI/mac80211 占位，`tools/rtw89_syntax.sh` 用内核
工具链做 `-fsyntax-only`。结果：

```
efuse.c pci.c fw.c mac.c rtw8852b.c  → 0 error
全量 19 个 .c：12 个 0 error；core.c 275、phy.c 44（vif/sta/tx/rx 与 RF，
M2/M3 再补）；cam/regd/sar/chan 为 key/法规/信道，按需补
```

**M1c 第一段已上板**：`rtw89_adapter/hci.c` 实现 `readl/writel`、内存分配、
最小 `hci_ops`，驱动在 M0 之后调用 `rtw89_adapter_smoke_test()`，用上游的
`struct rtw89_dev` 和 `rtw89_read32()` 读真实寄存器：

```
port: smoke=1 iso=0x51dcfee1 cfg1=0x0c491d3d
```

**M1c-3 已链接进内核**：16 个上游 `.c`（core/pci/mac/fw/phy/efuse/
tables）与 `linux_compat/linux_compat.c`、`mac80211_*.c` 一起链进内核，289 个
`rtw89_*` 符号；镜像 782 KB → 1.36 MB，真机启动和 `/proc/wifi` 都正常。
运行期已实现：PCI config/BAR2、DMA 恒等区 0xED000000、skb、固件读取、
ktime/random/napi/bh。

**M1 已达成（2026-12-06）**：`rtw89_pci_probe()` 在真机上全程跑通，
固件 **0.27.32.1** 下载成功，`chip_id=0x1 cv=1`、`efuse=1`、`rfe_type=1`：

```
probe: rc=0 chip_id=0x1 cv=1 efuse=1
stage: M1 (fw downloaded, efuse read)
```

三个关键修复：① 返回指针/64-bit 的运行期 API 必须显式声明（否则
0xed000000 被符号扩展成 0xffffffffed000000）；② skb 数据必须来自
0xED000000 恒等 DMA 区（否则 FWDL security fail）；③ `my_vsnprintf`
收 va_list，不能直接当 printf 调用。

**M2 已达成**：`rtw89_core_start()` 返回 0（MAC/BB/RF up），随后
`/proc/wifi` 显示 **M2b (beacon rx)**，在 ch1/6/11/36/149 扫到
ChinaNet-TN6L 等邻居 AP，累计 64 个 beacon。RX 链路（RF→BB→MAC→
PCIe BD 环→rtw89_core_rx）已通。

**M3 已达成**：自研 MLME 完成 scan → open auth → assoc，真机与
`yeteng-AAA1`（60:83:e2:8f:aa:a1，ch6，WPA2）关联成功，AID=3：

```
mlme: auth=1 assoc=1 aid=3 bssid=60:83:e2:8f:aa:a1 ssid=yeteng-AAA1
stage: M3 (associated)
```

**下一步**：WPA2-PSK 4-way（PBKDF2/PTK、EAPOL-Key msg2/msg4、装 CCMP
key），然后 lwIP netdev + DHCP。

**M4 已达成（2026-12-06）**：WPA2-PSK 4-way + CCMP 双向数据。

真机串口（yeteng-AAA1，AID=2）：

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
stage: M4 (4-way done, CCMP data ok)
```

结论：**加密 ARP 拿到了网关 192.168.100.1 的回复，DHCP Discover
拿到了 192.168.1.1 的 Offer**（192.168.100.1 是 AP 上的另一台设备/
代理 ARP；AP 的 LAN 实际是 192.168.1.0/24）。两条回复都是加密单播/
加密广播，RX 侧都正确解出了 LLC/ARP/IPv4，说明：
① PTK/GTK 已经装进硬件 sec CAM；
② TX 方向 CCMP 加密被 AP 接受并转发；
③ RX 方向硬件解密（PTK 单播 + GTK 组播）正常。

### M4 的四个关键坑（都只在真机上现形）

1. **地址 CAM / MAC port 没配 → 硬件不 ACK 单播管理帧**。
   绕过 mac80211 后只做了 MAC/BB/RF 初始化；`addr_cam` 里没有 SMA，
   MAC 不替我们 ACK auth/assoc response，AP 只能反复重传（串口里
   auth/assoc response 各 7~8 次），也不会启动 4-way。
   修法：构造最小 `struct ieee80211_vif` + `struct rtw89_vif`
   （mac_id/addr/bssid/port=0/net_type），调用
   `rtw89_mac_add_vif()` → `rtw89_mac_vif_init()`（port cfg +
   `rtw89_fw_h2c_cam` 写地址 CAM）；关联后再 `port_update` + join/cam
   H2C 切到 INFRA/AID。修完后 auth/assoc response 各只收 1 次。
2. **EAPOL-Key 的 key_info 是大端**，一开始按小端读，msg1 的
   0x008a 被读成 0x8a00，ACK/MIC 位全错，msg1 一直计 0。
3. **RX 路径带 4 字节 FCS**（QoS Null 是 26+4=30 字节）。EAPOL MIC
   必须按 EAPOL 自己的 length 字段截断，不能把 FCS 算进去，否则
   msg3 MIC 一定 mismatch。
4. **8852B 的 `hw_sec_hdr=false`**，`rtw89_cam_sec_key_add()` 会给
   key 置 `IEEE80211_KEY_FLAG_GENERATE_IV`：主机必须自己把 8 字节
   CCMP 头（含 PN）插到 802.11 头和 LLC 之间，硬件只负责加密。
   不插 CCMP 头就发加密帧，AP 会静默丢弃。PN 对每个 PTK 单调递增。

### 偶发 assoc timeout（2026-12-06 修复）

现象：偶发首启 `auth rsp status=0` 正常，但 `assoc tx -> 0` 之后
完全收不到 assoc response，1s 后超时；下一次启动又正常。

推断根因：`rtw89_mac_add_vif()` 里的 role_maintain / join_info / cam
都是**异步 H2C**。旧代码在它返回后立刻发 auth/assoc，固件可能还在
处理 H2C，assoc request 在 MACID/port 状态切换期间被丢掉；auth 有时
能挤过去，所以表现为"auth 成功、assoc 没回"。

修复（`mlme.c`）：

1. 把 PMK 推导（约 100ms）移到 `mlme_vif_add()` **之后**，天然形成
   settle delay；收到 msg1 前 PMK 已经准备好，不影响 4-way。
2. auth response 后多等 40ms 再发 assoc。
3. 最多 3 次 auth+assoc 重试；失败时发 deauth (reason 3) 清 AP 侧旧
   关联状态，重新 `set_channel` 后再试。每次重试用新的 sequence number。
4. 失败日志带上 `rx/mgmt/assoc_rx/deauth` 增量：
   `assoc timeout attempt N status=... rx=... mgmt=... assoc_rx=... deauth=...`
   下次再偶发可以直接区分"AP 根本没回" / "回了 deauth" / "RX 没收到"。

验证：连续 **8 次冷启动，8/8 都是 `4-way: state=4`**，无 timeout。
`/proc/wifi` 新增 `mgmt: rx=... auth_rx=... assoc_rx=... deauth_rx=...`。

**M5 已达成（2026-12-06）**：wl0 接入 lwIP、DHCP、ping 通网关。

真机（yeteng-AAA1，AP LAN 192.168.1.0/24，网关 192.168.1.1）：

```
[net] wl0 mac=d0:39:57:60:e4:b1 mtu=1500
[net] wl0 DHCP started
[net] wl0 up ip=192.168.1.200/255.255.255.0 gw=192.168.1.1
stage: M5 (wl0 up, DHCP)

/ # ping -c 2 192.168.1.1
64 bytes from 192.168.1.1: seq=0 ttl=128 time=65.958 ms
64 bytes from 192.168.1.1: seq=1 ttl=128 time=70.001 ms
2 packets transmitted, 2 packets received, 0% packet loss

/ # wget -O /tmp/ap.html http://192.168.1.1/
ap.html              100% |********************************|  4468  0:00:00 ETA
'/tmp/ap.html' saved
```

TCP 也通了（AP 管理页面 4468 B，`wget` 100%）。

netlink 现在同时列出三块网卡，默认路由仍是 eth：

```
ip addr   ->  lo / av0 (192.168.100.2) / wl0 (192.168.1.200)
ip route  ->  default via 192.168.100.1 dev av0
              192.168.100.0/24 dev av0
              192.168.1.0/24 dev wl0
```

所以**默认 `ping baidu` 走 eth**；有线侧没有 NAT/外网时会 100% 丢包。
用 `ip route replace default via 192.168.1.1` 把 default 切到 wl0 后，
`ping baidu.com` 实测 2/2（50–290 ms）。切回：
`ip route replace default via 192.168.100.1`。
`dev wl0` 语法还不支持（缺 `SIOCGIFINDEX`），要用 `via X`。

实现：

- `net/lwip_port/netif_wifi.c`：wl0 的 lwIP netif。TX 把 pbuf 拼成
  以太网帧交给 `rtw89_mlme_send_eth()`；RX 由 `mlme_rx_data()` 把
  FromDS 帧剥成以太网帧后 `netif->input()`。
- `net/net.c`：`net_init()` 里 `wifi_netif_add()`（有线 av0 之后，
  不抢默认网卡）；`net_poll_once()` 每轮调 `wifi_netif_poll()`，
  后者非阻塞地轮询 WiFi RX 环。有线/WiFi 共用 net-poll 和 net 锁。
- `mlme.c`：新增 `rtw89_mlme_send_eth/get_mac/linked/poll_once`；
  RX 侧只把 **ToDS=0/FromDS=1、addr2==BSSID、to_me 或组播** 的
  IPv4/ARP 帧交给 lwIP，过滤掉别的 BSS 和本机 TX 回环。
- `LWIP_DHCP 1`，并把 `net/lwip/src/core/ipv4/dhcp.c` 加进
  `LWIP_CORE_SRCS`；`LWIP_DHCP_DOES_ACD_CHECK 0` 省掉 ACD 依赖。
- **DMA 回收**：`alloc_skb()` 原来从 0xED000000 恒等区 bump 分配，
  `kfree_skb()` 只释放 `struct sk_buff`、不还 DMA 数据，
  `ieee80211_tx_status_ni()` 还是空桩。运行一会儿 `alloc_skb()` 就
  返回 NULL（`mlme_tx_ccmp` 返回 -ENOMEM，日志 `tx eth ERR -12`），
  ping 的 ARP 发不出去。现在：
  `struct sk_buff` 记录 `dma/dma_size`，`kfree_skb()` 归还；
  `dma_free_coherent()` 实现按地址排序、可合并的 free list；
  `ieee80211_tx_status_ni()` 在 TX 完成时 `kfree_skb()`。

**下一步**：
- 速率控制：现在数据帧固定 CCK1（2.4G），ping RTT 40~100ms；
  后续接 rtw89 的 RA/rate 表或至少按信号选 6/12/24M。
- 默认路由/双网卡：av0 仍是默认；`ip route replace default via X`
  可以切到 wl0。缺少 `SIOCGIFINDEX`，所以 `ip ... dev wl0` 名称解析
  还不行，`ifconfig wl0` 也还不支持。
- TCP 吞吐、DHCP lease 续约、netlink/ifconfig 暴露 wl0。
- DMA 区已减压：`RTW89_PCI_RX_BUF_SIZE` 从 11460 降到 **4096**
  （`pci.h` 加了 `#ifndef` 守卫，`drivers.mk` 覆盖；我们不做 A-MPDU）。
  RX 环占用从 ~5.7 MB 降到 ~2 MB，8 MB 恒等区剩余 ~6 MB。
- **RX skb 泄漏**：`ieee80211_rx_napi` 桩只把帧交给 MLME，没有像
  mac80211 那样释放 skb。RX 环每收一帧（含 beacon）就漏一个 ~4 KB
  的 DMA skb，beacon ~10/s，几分钟就把剩余 DMA 区吃光，表现为
  `tx eth ERR -12` / `ping: sendto: No buffer space available`。
  修复：`ieee80211_rx_napi` 处理完同步调用 `kfree_skb(skb)`。
  实测 60 次 1000 B ping + `pip download six` 后 `tx_ok=135
  tx_err=0`，不再出现 -ENOMEM。
  `/proc/wifi` 的 `eth:` 行保留 `mem/nospc/other` 分类便于长期观察。

- M1a：rtw89 8852B 子集已落到 `driver/wifi/rtw89/`（BSD-3-Clause，
  保留 SPDX/版权，见该目录 `README.md`/`COPYING`）；
- M1b：写 `driver/wifi/rtw89_adapter/` 的 Linux 兼容层，先让 `pci.c` +
  `fw.c` 编译通过；`core.c`/`mac.c` 按需替换 mac80211 调用；
- M1c：固件下载（`rtw89/rtw8852b_fw-1.bin`，用 `.incbin` 或 rootfs）；
- 实现 PCIe DMA 环（TXBD/RXBD）、H2C/C2H、固件分段下载、FWDL_OK 事件；
- 实现 `request_firmware` 等价物（`.incbin` 或 rootfs 读取）；
- 实现 `udelay/msleep`、timer、workqueue 的最小 shim；
- 读 efuse（chip version、MAC 地址）。

**验收**：`FWDL_OK` + `hal_read_chip_info` 拿到正确 chip id/MAC；
RX ring 能收到固件启动后的 C2H 事件。

### M2 — MAC/PHY 初始化与第一个 802.11 帧（2–4 周）
- `halbb`/`halrf` 上电时序、RF 校准、Coex（WiFi-only 可关 BT）；
- 配 RX filter，收到 beacon；
- 组一个 probe request 发出去。

**验收**：扫描到周围 AP 的 SSID（扫到 ≥1 个）。

### M3 — scan / auth / assoc（2–3 周）
- vendor `core/rtw_scan.c` + `rtw_mlme_ext.c` 的状态机；
- 替换 `net_device`/`skb` 的上层接口，保留 802.11 帧构造；
- 关联成功、拿到 AID。

**验收**：`assoc success` + 收得到 AP 的 EAPOL/ARP。

### M4 — WPA2-PSK 4-way + CCMP（1–2 周）
- 自己实现 supplicant：PBKDF2(SSID, passphrase) → PMK，
  PRF-512 → PTK，EAPOL-Key 1/4~4/4，MIC 校验，装 GTK/PTK 到 CAM；
- 复用 vendor `rtw_security.c` 的 CCMP 软件实现（或芯片硬件加解密）；
- 用 `wpa_supplicant` 的抓包做对照。

**验收**：4-way 完成，能收发加密的单播/组播帧。

### M5 — 接入 lwIP + DHCP（1 周）
- WiFi 作为一个新的 `netdev_t` 注册；`netif_add` 第二个 netif；
- 打开 `LWIP_DHCP`，实现 DHCP client（lwIP 自带）；
- 路由/默认网卡选择：有线优先，WiFi 作为默认或按 metric 选择；
- 用户态控制面：`/proc/net/wifi` 或 ioctl（scan/join/status）。

**验收**：`ping` 通网关/公网，`wget` 下载一个文件。

---

## 5. 必须实现的 shim 清单（M1 起逐步补齐）

| 类别 | 最小 API |
|---|---|
| 内存 | `kmalloc/kzalloc/kfree/vmalloc/vfree`、GFP 常量 |
| 字符串 | `memcpy/memset/memcmp/str*`（已有）、`snprintf/vsnprintf/sscanf` |
| 锁 | `spin_lock_irqsave/irqrestore`（注意 Avatar 的 flags 是调用点局部变量）、`mutex_*`、`atomic_*` |
| 定时/延迟 | `jiffies`、`mod_timer/del_timer`、`msleep/udelay/mdelay`、`time_after` |
| 工作队列 | `INIT_WORK/schedule_work/flush_scheduled_work`、`tasklet_*` |
| skb | `alloc_skb/dev_kfree_skb/skb_put/skb_push/skb_pull/skb_reserve/skb_queue_*` |
| netdev | `alloc_etherdev/register_netdev/netif_rx/netif_carrier_*` → 映射到 `netdev_t`/lwIP |
| PCI | config 读写、`pci_enable_device/set_master`、BAR 映射、MSI/MSI-X 或 INTx |
| DMA | 一致性内存：identity 物理区 + cache clean/invalidate（AArch64 非一致） |
| 线程 | `kthread_run/wake_up_process/completion`（vendor 的 `rtw_cmd` 线程） |
| 配置面 | 用自定义 ioctl 替换 cfg80211/wext（scan/join/get_station） |

**总线裁剪**：删 `os_dep/linux/{usb,sdio}_*.c`、`phl/hal_g6/*usb*`、
`btc/`（BT 共存）、`test*/`、`hal8852b_fw*.c`（若改用外部固件）。

---

## 6. 关键风险

1. **U-Boot 是否真的枚举了 l0**（3.3V regulator 使能、PERST#）。
   - 症状：M0 读 config 得到 `0xffffffff`，或 LTSSM 不在 L0。
   - 对策：先看 U-Boot `pci` 输出；若没枚举，需要自己写 PCIe host
     （CRU 时钟 + combphy + LTSSM），工作量 +2–4 周。
2. **DMA 一致性**：内核把 4 GiB 设备窗口映射成 Device memory，DMA 区
   可以像 r8169 一样放在 `0xEC000000` 恒等区；但 8852BE 的 TX/RX ring
   对 cache 属性敏感，`dma_alloc_coherent` 必须真的做 clean/invalidate。
3. **RF 校准不可裁**：`halbb`/`halrf` 的寄存器表与上电时序是最大的
   不确定项；vendor 代码里大量 `rtw_mdelay`/`rtw_udelay` 的时序不能删。
4. **固件版本匹配**：vendor 固件必须用 vendor 驱动的版本；
   混用 rtw89 固件会 FWDL 失败（section header 不同）。
5. **MSI/MSI-X**：RK3588 的 MSI 需要 ITS 支持，内核目前没有。
   M1 先用轮询 ISR 状态寄存器（r8169 同款），M5 再评估 INTx/MSI。

---

## 7. 构建与上板

```bash
# M0 probe。rk3588 的 platform.conf 默认声明了 wifi 设备，所以
#   不写 WIFI= 也会编进探测；WIFI=none 可以关掉（r8169 不受影响）。
make PLATFORM=rk3588-aarch64 LOG=info SMP=8 kernel -j8
make PLATFORM=rk3588-aarch64 WIFI=none kernel -j8      # 关掉 WiFi 探测
# 详细寄存器/Capability 日志
make PLATFORM=rk3588-aarch64 WIFI=rtl8852be LOG=debug LOG_MODULES=driver kernel -j8
```

上板（SD-first，见 `platforms/rk3588-aarch64/DEV_GUIDE.md`）：

```bash
make PLATFORM=rk3588-aarch64 LOG=info kernel -j8
# 把 build/rk3588-aarch64/kernel_aarch64.bin 放回 SD p1
tools/rk3588_power.py cycle
```

预期日志（成功）：

```
[drv] rtl8852be ready (wifi0)
[rtl8852be] visible: 10ec:b852 bar0=0xf2200000 link=L0 msix=1 msi=1
```

失败时看这两行：
```
[rtl8852be] LTSSM not L0: 0x........ (pcie2x1l0 未上电/未枚举)
[rtl8852be] config id=0xffffffff (iATU 未指向 bus 0x20 设备，或 l0 未枚举)
```

---

## 8. 参考源码

- vendor：`https://github.com/HRex39/rtl8852be`（`main`，commit
  `68212c16b229080742280f954b3ffde173e63fcc`，2022-12-22）。已 clone 到
  `/tmp/rtl8852be`（31 MB，354 个 .c）；**GPL 许可，不要直接拷进本仓库**。
- mainline rtw89（本机已有，做寄存器/流程对照）：
  `/home/ajax/kbuild/linux-6.2.15/drivers/net/wireless/realtek/rtw89/`
- 固件：`/lib/firmware/rtw89/rtw8852b_fw-1.bin.zst`
- RK3588 PCIe APB 寄存器（LTSSM）：`0xfe170000 + 0x300`
- 主 BSP DTS：`/home/ajax/Desktop/Project/rk3588/testos-reflector/tools/orangepi5/rk3588-orangepi-5-plus.dts`

---

## 9. 已收编源码与移植层边界

```
driver/wifi/
├── rtl8852be.c          # PCIe 设备/板级入口（ATU/BAR/固件头、/proc 状态）
├── rtw89/               # vendored Linux 6.2.15 rtw89 8852B 子集（BSD-3，不改）
│   ├── pci.c fw.c mac.c phy.c efuse.c cam.c chan.c ps.c coex.c ...
│   ├── rtw8852b*.c      # chip info / 寄存器表 / RFK 表
│   ├── reg.h txrx.h util.h core.h
│   ├── COPYING          # BSD-3-Clause
│   └── README.md        # 来源、裁剪清单、许可证、收编状态
├── linux_compat/        # Linux kernel API shim
│   ├── include/         # linux/、net/mac80211.h、rtw89_os.h
│   └── linux_compat.c   # PCI/DMA/skb/固件加载/NAPI
├── rtw89_adapter/       # rtw89 专属适配
│   ├── hci.c            # MMIO/hci_ops
│   ├── probe.c          # rtw89_pci_probe/core_start + wifi_station_start()
│   └── rtw8852be_info.c
├── station/             # STATION 控制面/数据面
│   ├── station_internal.h
│   ├── station.c        # 生命周期/TX/RX 分发/数据面入口
│   ├── scan.c           # BSS/beacon/信道
│   ├── join.c           # auth/assoc/deauth/connect
│   ├── eapol.c          # 4-way/PTK/GTK
│   ├── data.c           # CCMP TX/RX 解包
│   └── stats.c          # 计数器 + wifi_station_get_stats()
├── security/            # 硬件无关的 802.11 安全原语
│   ├── wpa.c            # WPA2-PSK / PBKDF2 / PRF / AES-KW
│   └── wpa.h
├── mac80211/            # 独立 mac80211/cfg80211 兼容层
│   ├── mac80211_compat.c # cfg80211/生命周期占位 + 信道频率
│   ├── mac80211_rx.c    # RX 交给自研 MLME
│   └── mac80211_tx.c    # TX 完成释放 skb
└── ...
net/lwip_port/netif_wifi.c          # lwIP wl0（只做数据面适配）
include/driver/wifi_data_path.h     # driver <-> net 数据面接口
include/driver/wifi_station.h       # station 统计（后续 scan/connect）
```

**边界原则**：
- `rtw89/` 里的文件保持上游原样，**不改**；需要改的行为都放 `rtw89_adapter/`。
- `linux_compat/include/net/mac80211.h` 只提供真正用到的类型/函数；
  `mac80211.c` 不编译，扫描/关联/WPA2 由 `station/` 实现。
- `coex.c`/`ps.c`/`regd.c`/`sar.c`/`ser.c` 先做最小桩或裁剪。
- `driver/wifi` 的数据面不 include lwIP；`net/lwip_port` 只通过
  `include/driver/wifi_data_path.h` 调 WiFi。

**架构审计/重构路线**：当前 `probe -> scan -> connect -> lwIP` 是一条直线，
原来的 `mlme.c` 已拆成 `station/station.c`、`scan.c`、`join.c`、`eapol.c`、
`data.c`，连接从 probe 移到 `wifi_station_start()`。分层问题和目标结构见
[`ARCHITECTURE.md`](ARCHITECTURE.md)。下一步是生命周期反转：netif 先 add，
link up 后再 DHCP；以及 Bus/OS 适配层拆分。

**移植顺序（每个阶段都要能单独编译/上板）**：
1. 寄存器访问 + chip ID/efuse 读取（不下载固件）；
2. PCIe DMA 环 + `pci.c` 初始化；
3. FWDL + C2H/H2C（`fw.c`、`mac.c` 的 firmware 部分）；
4. MAC/BB/RF 初始化（`mac.c`、`phy.c`、`rtw8852b_rfk.c`、表）；
5. RX/TX 最小路径（收 beacon、发 probe request）；
6. 自研 MLME（scan/auth/assoc）；
7. WPA2 4-way + CCMP；
8. lwIP netdev + DHCP。
