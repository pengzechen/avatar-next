/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   platforms/k3-riscv64/platform.c — SpacemiT K3 板级代码

   一、看门狗（启动时关闭）
   ────────────────────────────────────────────────────────────────
   vendor U-Boot 每次启动都会以 60s 超时启动 `watchdog@d4014000` 并自己
   喂狗；`go` 之后如果没人管，60 秒后整机复位（没有 panic，看起来像
   “自己重启”）。

   实测：U-Boot 里 `wdt stop` 有效；但 K1x 驱动那套“解锁 + WCR=1”喂狗
   序列在 K3 上写不进去（计数器纹丝不动）—— K3 主域看门狗是另一个
   compatible（`spacemit,k1,wdt`），WCR 语义与 K1 的 `spacemit,soc-wdt`
   不同，而 K3 的 vendor 驱动源码目前拿不到。

   所以在驱动搞清之前，按 `wdt stop` 的做法在启动时直接关掉它：
   写 WCR=1 重装计数器，再写 WMER(0xB8)=0 关闭。这样上板不需要再手动
   敲 `wdt stop`。TODO: 拿到 K3 vendor 驱动后改成“保留看门狗 + 定时喂”。

   二、reboot 兜底
   ────────────────────────────────────────────────────────────────
   `platform_watchdog_force_reset()` 在 SBI SRST 没生效时，把 timeout
   调到最小、重新使能“计数 + 复位”，等硬件自己复位。
*/

#include "mmio.h"
#include "driver/driver.h" /* device_mmio() */
#include "klog.h"          /* KLOG_INFO */
#include "platform/platform_ops.h"

static const char platform_marker[] __attribute__((unused)) = "k3-riscv64";

#define K3_WDT_BASE    0xD4014000UL
#define K3_WDT_WFAR    0xB0U /* 写保护解锁：写 0xBABA */
#define K3_WDT_WSAR    0xB4U /* 写保护解锁：写 0xEB10 */
#define K3_WDT_ENABLE  0xB8U /* WMER：0x3 = 计数器 + 复位/中断 */
#define K3_WDT_TIMEOUT 0xBCU /* WMR：timeout << 8（256Hz） */
#define K3_WDT_STATUS  0xC0U /* WSR：写 0 清状态 */
#define K3_WDT_WCR     0xC8U /* WCR：K1 上写 1 = 重装计数器（K3 不生效） */
#define K3_WDT_COUNTER 0xCCU /* WVR：当前计数值 */

static uintptr_t g_k3_wdt_base;

/*
   写一个受保护寄存器。注意：**每次写之前都必须重新解锁**，和 vendor
   驱动（U-Boot/U-Boot spacemit_wdt.c、Linux k1x_wdt.c）的 spa_wdt_write()
   一致。只解锁一次连写多个寄存器时，第二个写会被硬件忽略。
*/
static void k3_wdt_write(uint32_t off, uint32_t val)
{
    write32(0xBABA, (volatile void *)(g_k3_wdt_base + K3_WDT_WFAR));
    write32(0xEB10, (volatile void *)(g_k3_wdt_base + K3_WDT_WSAR));
    write32(val, (volatile void *)(g_k3_wdt_base + off));
}

static uint32_t k3_wdt_read(uint32_t off)
{
    return read32((const volatile void *)(g_k3_wdt_base + off));
}

static void k3_wdt_disable(void)
{
    /* 和 `wdt stop` 等价：先重装计数器，再关 WMER */
    k3_wdt_write(K3_WDT_WCR, 0x1);
    k3_wdt_write(K3_WDT_ENABLE, 0);
}

void platform_watchdog_init(void)
{
    if (g_k3_wdt_base == 0)
        g_k3_wdt_base = device_mmio(K3_WDT_BASE);

    k3_wdt_disable();

    KLOG_INFO("[wdt] K3 watchdog disabled (en=%u, was 60s from U-Boot)\n", (unsigned)k3_wdt_read(K3_WDT_ENABLE));
}

/*
   platform_watchdog_force_reset — reboot 的兜底

   SBI SRST 没生效时，把 timeout 改到最小、重新使能“计数 + 复位”，然后
   等硬件复位。WMER 的写是验证过能生效的（`wdt stop` 就是它），WMR 与之
   同属受保护寄存器，尽力而为。
*/
void platform_watchdog_force_reset(void)
{
    if (g_k3_wdt_base == 0)
        g_k3_wdt_base = device_mmio(K3_WDT_BASE);

    k3_wdt_write(K3_WDT_STATUS, 0);
    k3_wdt_write(K3_WDT_TIMEOUT, 0x1); /* 最小超时 */
    k3_wdt_write(K3_WDT_ENABLE, 0x3);  /* 计数 + 复位/中断 */
    k3_wdt_write(K3_WDT_WCR, 0x1);     /* 重装计数器 */

    for (;;)
        __asm__ volatile("wfi" ::: "memory");
}
