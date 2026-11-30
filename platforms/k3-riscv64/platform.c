/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   platforms/k3-riscv64/platform.c — SpacemiT K3 板级代码

   目前只有一件事：接管 vendor U-Boot 拉起的硬件看门狗。

   vendor U-Boot 每次启动都会以 60s 超时启动 `watchdog@d4014000` 并自己
   喂狗；`go` 之后如果没人喂，60 秒后整机复位（没有 panic，看起来像
   “自己重启”）。Linux 的做法是 watchdog 驱动使能后自己定时喂狗，这里
   照做：`platform_watchdog_init()` 在启动早期先喂一次，
   `platform_watchdog_kick()` 由 timer tick 调用，内部限频到 1s 一次。

   喂狗而不是关狗：内核真卡死时看门狗仍然会复位，和 Linux 行为一致。

   寄存器布局来自 vendor 的 U-Boot 驱动（`drivers/watchdog/spacemit_wdt.c`）：
     +0xB0 WFAR  写 0xBABA 解锁
     +0xB4 WSAR  写 0xEB10
     +0xB8 ENABLE（不碰，保持 U-Boot 配的 60s 超时）
     +0xC0 STATUS 写 0 = 清状态/重装计数器（喂狗）
     +0xC8 RESET_EN 写 1 = 允许看门狗复位
*/

#include "mmio.h"
#include "driver/driver.h" /* device_mmio() */
#include "driver/time.h"   /* timer_get_uptime_ms() */
#include "platform/platform_ops.h"

static const char platform_marker[] __attribute__((unused)) = "k3-riscv64";

#define K3_WDT_BASE     0xD4014000UL
#define K3_WDT_WFAR     0xB0U
#define K3_WDT_WSAR     0xB4U
#define K3_WDT_STATUS   0xC0U
#define K3_WDT_RESET_EN 0xC8U

/* 60s 超时，1s 喂一次留足余量 */
#define K3_WDT_PET_MS 1000ULL

static uintptr_t g_k3_wdt_base;
static uint64_t g_k3_wdt_last_ms;

static void k3_wdt_write(uint32_t off, uint32_t val)
{
    write32(val, (volatile void *)(g_k3_wdt_base + off));
}

static void k3_wdt_pet(void)
{
    /* 写保护解锁（顺序和 vendor 驱动一致） */
    k3_wdt_write(K3_WDT_WFAR, 0xBABA);
    k3_wdt_write(K3_WDT_WSAR, 0xEB10);

    /* 清状态 = 重新装载计数器；保持 reset enable */
    k3_wdt_write(K3_WDT_STATUS, 0);
    k3_wdt_write(K3_WDT_RESET_EN, 1);
}

void platform_watchdog_init(void)
{
    if (g_k3_wdt_base == 0)
        g_k3_wdt_base = device_mmio(K3_WDT_BASE);

    g_k3_wdt_last_ms = 0;
    k3_wdt_pet();
}

void platform_watchdog_kick(void)
{
    uint64_t now;

    if (g_k3_wdt_base == 0)
        return; /* platform_watchdog_init() 还没跑 */

    now = timer_get_uptime_ms();
    if (now - g_k3_wdt_last_ms < K3_WDT_PET_MS)
        return;

    g_k3_wdt_last_ms = now;
    k3_wdt_pet();
}
