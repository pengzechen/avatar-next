/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   platforms/common/platform_ops.c — 所有平台共用的平台实现

   QEMU virt / RK3588 / SG2002 都链接本文件: klog 的物理 UART 输出、
   panic 停机与关机。平台差异只体现在 arch.h 以及下面按架构的
   PSCI / SBI / ACPI 分支里。
*/

#include "platform/platform_ops.h"
#include "types.h"
#include "arch.h"
#include "exception.h"             /* arch_irq_disable()(统一的中断屏蔽原语) */
#include "platform/platform_cfg.h" /* platform_conf_scan */
#include "driver/driver.h"         /* drivers_init(DRV_PHASE_EARLY) */
#include "driver/serial.h"         /* serial_putc/serial_puts */
#include "debug/backtrace.h"       /* platform_panic() 里打调用栈 */
#include "klog.h"                  /* klog_panic_begin() */
#if ARCH_X86_64
#include "arch/x86_64/io.h" /* x86 Port I/O: outw 用于 ACPI shutdown */
#endif

/* Transmit a single character */
static void platform_uart_putc(char c)
{
    serial_putc(c);
}

/* Transmit a null-terminated string */
static void platform_uart_puts(const char *s)
{
    serial_puts(s);
}

/*
   UART output functions for klog
*/
void uart_putchar(char c)
{
    platform_uart_putc(c);
}

void uart_putstr(const char *s)
{
    platform_uart_puts(s);
}

/* Platform panic - hang forever */
static void platform_panic_impl(void) __attribute__((noreturn));

static void platform_panic_impl(void)
{
    /*
       关中断：统一用 arch_irq_disable()(include/arch/<arch>/exception_impl.h)。
       这里原来按架构各写一遍 msr daifset, #0xF / csrw sie,sip / cli。
    */
    arch_irq_disable();

    /* Hang */
    while (1) {
#if ARCH_AARCH64
        __asm__ volatile("wfe");
#elif ARCH_RISCV64
        /* RISC-V: Use infinite loop with wfi, but also add a memory barrier */
        __asm__ volatile("wfi" ::: "memory");
#elif ARCH_X86_64
        __asm__ volatile("hlt");
#endif
    }

    /* Never reached */
    __builtin_unreachable();
}

/* Platform shutdown - 走固件接口(PSCI/SBI)或 x86 ACPI */
static void platform_shutdown_impl(void) __attribute__((noreturn));

static void platform_shutdown_impl(void)
{
#if ARCH_AARCH64 || ARCH_RISCV64
    /*
          QEMU virt: write "shutdown" to the QEMU Power Management register.
          On the QEMU virt machine this is a syscon-poweroff device at
          0x08000000 (AArch64) / 0x100000 (RISC-V) -- but the portable
          way that works on both is the SBI SRST extension (RISC-V) or
          the PSCI SYSTEM_OFF call (AArch64).
    */
#if ARCH_AARCH64
    /*
           VHE 模式下内核运行在 EL2, 无法用 HVC 向上调用固件(HVC 从 EL2
           执行会触发 EC=0x16 回绕到自身异常向量)。
           改用 SMC 走 EL3 PSCI：SMCCC 32-bit PSCI SYSTEM_OFF = 0x84000008。
    */
    register unsigned long x0 __asm__("x0") = 0x84000008UL;
    __asm__ volatile("smc #0" ::"r"(x0) : "memory");
#elif ARCH_RISCV64
    /* SBI SRST extension: sbi_system_reset(SHUTDOWN, GRACEFUL) */
    register unsigned long a7 __asm__("a7") = 0x53525354UL; /* SBI_EXT_SRST */
    register unsigned long a6 __asm__("a6") = 0x0UL;        /* SBI_SRST_RESET */
    register unsigned long a0 __asm__("a0") = 0x0UL;        /* reset_type: shutdown */
    register unsigned long a1 __asm__("a1") = 0x0UL;        /* reason: no reason */
    __asm__ volatile("ecall" : "+r"(a0) : "r"(a7), "r"(a6), "r"(a1) : "memory");
#endif
#elif ARCH_X86_64
    /*
       x86_64 QEMU: write 0x2000 to ACPI PM1a control port (0x604)
       This triggers an ACPI power-off on QEMU Q35/i440fx machines.
       PM1a_CNT is a 16-bit register; must be written as a single outw.
    */
    outw(0x604, 0x2000);
#endif

    /* Fallback: hang if shutdown did not take effect */
    while (1) {
#if ARCH_AARCH64
        __asm__ volatile("wfe");
#elif ARCH_RISCV64
        __asm__ volatile("wfi" ::: "memory");
#elif ARCH_X86_64
        __asm__ volatile("hlt");
#endif
    }
    __builtin_unreachable();
}

/*
   platform_conf_init — 从生成的静态表提取内存布局和 PMM 保留区。

   纯数据操作, 不碰硬件; 但必须在 platform_early_init() 之前跑, 因为
   UART 驱动通过 platform_get_mmio() 查自己的基址。
*/
void platform_conf_init(void)
{
    platform_conf_scan();
}

/*
   platform_early_init — 配置最早需要的设备(UART)。

   必须在任何 KLOG_* 之前调用; 此时异常向量/中断控制器可以尚未初始化。
*/
/* 平台看门狗钩子的默认实现：没有看门狗的平台直接跳过 */
__attribute__((weak)) void platform_watchdog_init(void)
{}

__attribute__((weak)) void platform_board_init(void)
{}

void platform_early_init(void)
{
    /*
       最早的一步：串口驱动 probe。klog 依赖 uart_putchar，所以必须发生在
       任何 KLOG 之前。具体后端由 driver/ 的构建选择决定，这里不再知道
       pl011/dw/x86 的任何细节。
    */
    drivers_init(DRV_PHASE_EARLY);

    /*
       串口可用之后再接管看门狗：vendor U-Boot 可能已经拉起一个 60s 的
       硬件看门狗。放在 UART probe 之后是为了 init 里的诊断日志能打出来
       （WDT 有 60s，晚这几毫秒没有影响）。没有看门狗的平台是空操作。
    */
    platform_watchdog_init();

    /* 板级外设（K3: 风扇 PWM） */
    platform_board_init();
}

/*
   platform_panic - 所有 panic 的汇聚点(assert / assert_always / 各架构的
   内核态异常处理最终都走到这里)

   调用栈在这里打一次, 全站的断言就都自动带上了 —— 这是本功能收益最大
   的一处接入点。

   三步的顺序是有讲究的, 别调换：
     1. klog_panic_begin() —— 先摘掉 klog 的全局输出锁。崩溃完全可能发生在
        别的 CPU 正持锁的时候, 不摘锁就可能卡在那里, 下面两步都执行不到。
     2. backtrace_panic_enter() —— 让 backtrace 改走无锁 UART 通道,
        并且只打一次(panic 里再 panic 不会刷屏)。
     3. 最后才停机。
*/
void platform_panic(void)
{
    klog_panic_begin();
    backtrace_panic_enter();
    backtrace_print();

    platform_panic_impl();
}

void platform_shutdown(void)
{
    platform_shutdown_impl();
}

/* 平台级“最后一搏”复位：默认没有，K3 用看门狗实现 */
__attribute__((weak)) void platform_watchdog_force_reset(void)
{}

/*
   platform_reboot — 重启整机（不返回）

   1. 固件标准接口：RISC-V SBI SRST COLD_REBOOT / AArch64 PSCI SYSTEM_RESET；
   2. 返回了说明固件没做（或不支持），退到平台自己的强制复位。
   RISC-V 的 SRST 在 K3 这类 vendor 固件上不一定完整实现，所以兜底很必要。
*/
static void platform_reboot_impl(void) __attribute__((noreturn));

static void platform_reboot_impl(void)
{
    arch_irq_disable();

    /*
       平台专用复位优先：K3 的 vendor OpenSBI 在 SRST COLD_REBOOT 上会
       挂死在 M-mode（实测：执行 reboot 后整机无响应、也不复位），所以
       K3 先用看门狗把自己复位掉；其它平台这个弱符号是空实现，直接落到
       下面的固件标准复位。
    */
    platform_watchdog_force_reset();

#if ARCH_AARCH64
    /* PSCI SYSTEM_RESET（SMC32，function id 0x84000009） */
    register unsigned long x0 __asm__("x0") = 0x84000009UL;
    __asm__ volatile("smc #0" ::"r"(x0) : "memory");
#elif ARCH_RISCV64
    /* SBI SRST: reset_type = COLD_REBOOT(1), reason = NONE(0) */
    register unsigned long a0 __asm__("a0") = 1UL;
    register unsigned long a1 __asm__("a1") = 0UL;
    register unsigned long a6 __asm__("a6") = 0UL;
    register unsigned long a7 __asm__("a7") = 0x53525354UL;
    __asm__ volatile("ecall" : "+r"(a0) : "r"(a1), "r"(a6), "r"(a7) : "memory");
#elif ARCH_X86_64
    outb(0x64, 0xFE); /* 8042 keyboard controller reset */
#endif

    /* 固件复位也返回了：没有别的办法了，停机 */
    while (1) {
#if ARCH_AARCH64
        __asm__ volatile("wfe");
#elif ARCH_RISCV64
        __asm__ volatile("wfi" ::: "memory");
#elif ARCH_X86_64
        __asm__ volatile("hlt");
#endif
    }
    __builtin_unreachable();
}

void platform_reboot(void)
{
    platform_reboot_impl();
}
