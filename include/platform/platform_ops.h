/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   include/platform/platform_ops.h — 平台抽象接口

   实现在 platforms/common/platform_ops.c, 所有平台共用。
   platforms/<platform>/platform.c 只放该板的差异(当前仅作为平台 marker)。
*/

#ifndef PLATFORM_OPS_H
#define PLATFORM_OPS_H

/*
   platform_conf_init — 载入平台配置(纯数据, 不碰硬件)

   必须在 platform_early_init() 之前调用: UART 驱动通过
   platform_get_mmio() 取自己的 MMIO 基址。
*/
void platform_conf_init(void);

/*
   platform_early_init — 初始化最早需要的设备(UART)

   必须在任何 KLOG_* 之前调用。此时异常向量/中断控制器可以尚未初始化,
   本函数只做轮询模式的串口配置。
*/
void platform_early_init(void);

/*
   platform_watchdog_init / platform_watchdog_kick — 平台看门狗钩子

   弱符号，默认空实现。真板（例如 SpacemiT K3）如果启动时已经有硬件
   看门狗在跑（vendor U-Boot 会以 60s 超时拉起），可以在这里接管：
     - init：启动早期先喂一次，避免内核初始化期间到点复位；
     - kick：每个 timer tick 调一次，实现方自己限频（K3 每 1s 一次）。

   喂狗而不是关狗：内核卡死时看门狗仍然会复位，和 Linux 的 watchdog
   驱动行为一致。没有看门狗的平台保持空实现。
*/
void platform_watchdog_init(void);
void platform_watchdog_kick(void);

/*
   Platform panic - never returns
*/
void platform_panic(void) __attribute__((noreturn));

/*
   Platform shutdown / power-off - never returns
*/
void platform_shutdown(void) __attribute__((noreturn));

#endif /* PLATFORM_OPS_H */
