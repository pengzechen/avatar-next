/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   driver/wifi/wifi_pci_cfg.h — PCI config 窗口（iATU 映射区）的统一访问器

   两处代码需要读写同一类窗口，原来各写了一份访问器、字节偏移算法还
   不一样：

     - rtl8852be.c 的 wifi_cfg_rd32/rd16/rd8/rd16（板级探测、BAR 重定位）
     - rtw89_adapter/linux_compat.c 的 pci_read_config_byte/dword
       （rtw89 上游通过 pdev->cfg_base 访问）

   窗口本身只保证 32-bit 访问：8/16-bit 读必须“读所在 dword 再移位”。
   把这个偏移计算收口到一组 inline，两边共用，避免以后一边改了另一边
   没改。写操作保持 32-bit 就地写、8-bit 就地写（与原有行为一致，
   不做 read-modify-write）。

   注意：这些是“窗口访问器”，不是 BAR 上的寄存器访问器。BAR 上的
   MMIO（0xf2200000 起）请直接用 mmio.h 的 read32/write32。
*/

#ifndef DRIVER_WIFI_WIFI_PCI_CFG_H
#define DRIVER_WIFI_WIFI_PCI_CFG_H

#include "types.h"
#include "mmio.h"

/* dword：按 PCI 语义对齐到 4 字节边界。 */
static inline uint32_t wifi_cfg_read32(uintptr_t base, uint32_t off)
{
    return read32((const volatile void *)(base + (off & ~0x3U)));
}

static inline void wifi_cfg_write32(uintptr_t base, uint32_t off, uint32_t val)
{
    write32(val, (volatile void *)(base + (off & ~0x3U)));
}

/* word：落在 dword 的高/低半，用 (off & 2) * 8 定位。 */
static inline uint16_t wifi_cfg_read16(uintptr_t base, uint32_t off)
{
    return (uint16_t)(wifi_cfg_read32(base, off) >> ((off & 0x2U) * 8U));
}

/* byte：用 (off & 3) * 8 定位。 */
static inline uint8_t wifi_cfg_read8(uintptr_t base, uint32_t off)
{
    return (uint8_t)(wifi_cfg_read32(base, off) >> ((off & 0x3U) * 8U));
}

/*
   byte 写：窗口支持单字节写（M0 实测过 config 空间 8/16/32-bit 都可
   访问），所以直接写、不做 RMW —— 和原实现保持一致。
*/
static inline void wifi_cfg_write8(uintptr_t base, uint32_t off, uint8_t val)
{
    write8(val, (volatile void *)(base + off));
}

#endif /* DRIVER_WIFI_WIFI_PCI_CFG_H */
