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
   platform_watchdog_init — 平台看门狗初始化钩子

   弱符号，默认空实现。真板（例如 SpacemiT K3）如果启动时已经有硬件
   看门狗在跑（vendor U-Boot 会以 60s 超时拉起），在这里接管它。

   当前 K3 的做法是**启动时关闭**（等价于 U-Boot 的 `wdt stop`）：K3 主域
   看门狗的喂狗寄存器与 K1x 驱动不同，K1x 的 WCR=1 序列写不进去；拿到
   K3 vendor 驱动后再改成“保留看门狗 + 定时喂”。没有看门狗的平台保持
   空实现。
*/
void platform_watchdog_init(void);

/*
   platform_board_init — 板级外设初始化钩子（可选，默认空实现）

   在 platform_early_init() 里、串口和看门狗之后调用。K3 用它把风扇
   （CTF2301 @ I2C6）设到低占空比，避免内核不接管时风扇一直全速。
*/
void platform_board_init(void);

/*
   Platform panic - never returns
*/
void platform_panic(void) __attribute__((noreturn));

/*
   Platform shutdown / power-off - never returns
*/
void platform_shutdown(void) __attribute__((noreturn));

/*
   platform_reboot — 重启整机，never returns

   走固件标准复位（RISC-V SBI SRST COLD_REBOOT / AArch64 PSCI SYSTEM_RESET），
   固件不支持时再走 platform_watchdog_force_reset()（弱符号，默认空）。
*/
void platform_reboot(void) __attribute__((noreturn));

/*
   platform_watchdog_force_reset — 平台级“最后一搏”复位

   默认空实现。K3 用硬件看门狗把 timeout 调到最小来强制复位。
*/
void platform_watchdog_force_reset(void);

#endif /* PLATFORM_OPS_H */
