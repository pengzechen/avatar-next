/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   include/driver/wifi.h — WiFi 设备的平台配置

   WiFi 和 DRV_NET 分开：DRV_NET 是"唯一的有线网卡"（lwIP 的 av0），
   WiFi 需要在有线仍然可用的情况下并行探测/上线，将来还要注册第二个
   lwIP netif。绑定规则沿用驱动框架的"一个 class 一个后端"。

   地址约定（RK3588 / OrangePi 5 Plus）：
     cfg_base  U-Boot `pci enum` 之后由 iATU 映射到设备 config space 的
               ECAM 窗口（pcie2x1l0 = 0xf2000000）。内核早期页表已经把
               0xC0000000-0xFFFFFFFF 映成 Device memory，驱动直接按
               物理地址 + KERNEL_VMA 访问即可。
     apb_base  PCIe 控制器的 APB 寄存器块（LTSSM_STATUS 在 +0x300），
               用来在碰 config space 之前判断 link 是否已经到 L0。

   注意：这些地址不是"设备 BAR"，是 SoC 的固定窗口。设备的 BAR 仍然
   要从 config space 里读（M0 打印出来）。
*/

#ifndef DRIVER_WIFI_H
#define DRIVER_WIFI_H

#include "types.h"

typedef struct {
    uintptr_t cfg_base; /* PCIe config/ECAM 窗口（物理地址） */
    uintptr_t apb_base; /* PCIe 控制器 APB 基址（物理地址） */
    uint32_t bus;       /* 设备所在 root bus 号（仅用于日志/校验） */
} wifi_cfg_t;

/*
   /proc/wifi 的内容生成器。驱动在 probe 里填好状态，这里只做渲染。
   没编 WiFi 驱动时，fs/pseudofs/pseudofs.c 里的 weak 版本返回空。
*/
int wifi_status_dump(char *buf, size_t len);

#endif /* DRIVER_WIFI_H */
