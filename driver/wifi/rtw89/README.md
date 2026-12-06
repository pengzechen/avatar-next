# rtw89 — RTL8852BE 硬件层（vendored）

这里是从 Linux 收编的 `drivers/net/wireless/realtek/rtw89` **8852BE 子集**，
作为 Avatar OS WiFi 驱动的硬件层参考/来源。**源码保持上游风格，未修改**；
不要对这里跑 `make format`，也不要直接把它编进内核 —— 移植层在
`driver/wifi/rtw89_adapter/`。

## 来源

- 上游：Linux **6.2.15**，`drivers/net/wireless/realtek/rtw89/`
  （本机 `/home/ajax/kbuild/linux-6.2.15/`）。
- 只保留 8852B/8852BE 需要的文件；删掉了 8852A/8852C/8922 的芯片表、
  `mac80211.c`（mac80211 glue，我们用自研 MLME 取代）、`wow.c/h`
  （WoWLAN），以及上游 `Kconfig`/`Makefile`（我们的构建自己写）。
- 保留的 `rtw8852be.c` 只是 PCI ID/入口的参考资料，不参与编译。

## 许可证

每个文件的头部都是：

```
SPDX-License-Identifier: GPL-2.0 OR BSD-3-Clause
```

本项目选择 **BSD-3-Clause**（见 `COPYING`），因此可以把这些文件收编进
MIT 的 Avatar OS，同时保留每个文件里的版权声明和 SPDX 头。**不要**把
SPDX 头改成 MIT，也不要删掉 Realtek 的版权行。

> 对比：Realtek out-of-tree `rtl8852be` 是 GPL（文件头 GPL-2.0，仓库根
> LICENSE 是 GPLv3），**不能**直接收编进本仓库。

## 为什么不用上游原样的驱动

上游 rtw89 是 mac80211 驱动：扫描/关联/加密/收发都挂在 mac80211 上，
`core.h` 直接 `#include <net/mac80211.h>`，`core.c` 里有 155 处
`ieee80211_*`。我们的内核没有 mac80211/cfg80211，所以：

- **保留**：`pci.c`（PCIe HCI、DMA 环）、`fw.c`（固件下载/C2H）、
  `mac.c`（MAC 初始化、H2C）、`phy.c` + `rtw8852b_rfk*.c`（RF 校准）、
  `efuse.c` + `rtw8852b*.c`（chip/efuse 信息）、`cam.c`（key 表）、
  `reg.h`、`txrx.h` 和寄存器表；
- **替换**：`mac80211.c` → 自研 802.11 STA MLME + WPA2 supplicant；
- **裁剪/桩**：`coex.c`（WiFi-only 可以先关 BT 共存）、`ps.c`（先不做
  省电）、`regd.c`、`sar.c`、`ser.c`、`debug.c`、`wow.c`。

## 收编状态

- [x] 源码落到本仓库、保留 SPDX/版权
- [x] `rtw89_adapter/` 的 Linux 兼容层（list/workqueue/skb/kref/timer…）
- [x] `pci.c` + `fw.c` 先编译通过
- [x] 固件下载在真机上跑通（M1）
- [x] MAC/PHY 初始化（M2）
- [x] 自研 scan/auth/assoc（M3）
- [x] WPA2-PSK 4-way（M4）
- [x] 接入 lwIP（M5）

> 本地对上游的唯一改动：`pci.h` 的 `RTW89_PCI_RX_BUF_SIZE` 加了
> `#ifndef` 守卫，由 `driver/wifi/drivers.mk` 覆盖为 **4096**。
> 我们不做 A-MPDU，11460 的 RX buffer 会让 256×2 个 RX skb 占掉
> 8 MB 恒等 DMA 区的大部分，跑一段时间后 TX `alloc_skb()` 失败。

路线、工作量、验收标准和风险见
[`docs/wifi/RTL8852BE.md`](../../../docs/wifi/RTL8852BE.md)。
