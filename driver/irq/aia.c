/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   driver/irq/aia.c — RISC-V AIA（APLIC + IMSIC）中断控制器后端

   为什么需要它：SpacemiT K3（RVA23 / Smaia+Ssaia）**没有 PLIC**，外部中断
   走 APLIC → IMSIC 的 MSI 通路，S 模式本地中断文件通过 siselect/sireg 访问。
   现有 plic.c 在这块板子上一条寄存器都写不进去（0x0c000000 处没有设备）。

   当前阶段（first bring-up）只做两件事，够内核跑起来、能调度：
     1. S 模式 timer（scause=5）—— 挂 handler，`timer_arch_enable()` 自己写
        sie.STIE；timer 本身走 SBI TIME 扩展，与中断控制器无关。
     2. S 模式 IPI（scause=1）—— 通过 SBI IPI 扩展发送，SMP bring-up 用。

   **外部中断（scause=9 / SEIP）还没有实现**：APLIC 需要按 MSI 模式编程
   （domaincfg / sourcecfg / target），并把 MSI 地址指向本 hart 的 IMSIC
   中断文件（0xE0400000 + hart 索引 * 4KiB 组内偏移）。在它接上之前：
     - platform.conf 里 uart.irq_mode=false（控制台轮询）
     - block=ramblk（rootfs 用 U-Boot 预加载，不碰 SD/UFS 中断）
   这条通路接上之后 UART RX、SD、USB 才能用中断。

   注意：RISC-V 的 trap 入口是按 scause 直接分发的（boot/riscv64/exception.c
   的 interrupt_handlers[]），所以这里的 .dispatch 只在 aarch64/x86_64 语义下
   有意义；riscv 上真正的挂点是 irq_install(cause, fn)。
*/

#include "driver/irq.h"
#include "driver/driver.h"
#include "exception.h"
#include "arch/riscv64/sysreg.h"
#include "klog.h"

/* SBI IPI 扩展（与 plic.c 保持同一组常量） */
#define AIA_SBI_EID_IPI      0x735049UL
#define AIA_SBI_FID_SEND_IPI 0UL

static irq_handler_fn g_aia_timer_fn;
static void *g_aia_timer_ctx;
static irq_handler_fn g_aia_ipi_fn;
static void *g_aia_ipi_ctx;

/* scause=5 的钩子：转给 timer 驱动注册的 handler */
static void aia_timer_entry(void *frame)
{
    if (g_aia_timer_fn != NULL)
        g_aia_timer_fn(frame, g_aia_timer_ctx);
}

/* scause=1 的钩子：转给 IPI handler，并清 SSIP（电平型 pending 位） */
static void aia_ipi_entry(void *frame)
{
    if (g_aia_ipi_fn != NULL)
        g_aia_ipi_fn(frame, g_aia_ipi_ctx);

    CSR_CLEAR(sip, SIE_SSIE);
}

static int aia_register_timer(irq_handler_fn fn, void *ctx)
{
    g_aia_timer_fn = fn;
    g_aia_timer_ctx = ctx;
    irq_install(CAUSE_SUPERVISOR_TIMER, aia_timer_entry);
    return 0;
}

static int aia_register_ipi(irq_handler_fn fn, void *ctx)
{
    g_aia_ipi_fn = fn;
    g_aia_ipi_ctx = ctx;
    irq_install(CAUSE_SUPERVISOR_SOFTWARE, aia_ipi_entry);
    SET_SIE(SIE_SSIE);
    return 0;
}

static int aia_send_ipi(uint32_t hw_id)
{
    if (hw_id >= 64U)
        return -2;

    register uint64_t a0 __asm__("a0") = 1ULL << hw_id; /* hart mask */
    register uint64_t a1 __asm__("a1") = 0;             /* mask base */
    register uint64_t a6 __asm__("a6") = AIA_SBI_FID_SEND_IPI;
    register uint64_t a7 __asm__("a7") = AIA_SBI_EID_IPI;
    __asm__ volatile("ecall" : "+r"(a0), "+r"(a1) : "r"(a6), "r"(a7) : "memory");
    return (a0 == 0) ? 0 : -1;
}

/*
   timer 的使能在 timer_arch_enable() 里直接写 sie.STIE，这里不需要再做。
   保留成 0 返回值，让 IRQ 核心认为「该后端支持 timer」。
*/
static int aia_timer_enable(void)
{
    return 0;
}

/*
   TODO(AIA): 下面三个接口要等 APLIC + IMSIC 接上后才有意义。
   现在显式返回 -1，而不是假装成功 —— 设备驱动 probe 时会立刻发现
   「这块板子的外部中断还不能用」，不会带着半初始化状态继续。
*/
static int aia_enable(unsigned irq, bool on)
{
    (void)irq;
    (void)on;
    return -1;
}

static int aia_set_priority(unsigned irq, unsigned prio)
{
    (void)irq;
    (void)prio;
    return -1;
}

/* RISC-V 上不会被调用（trap 入口按 cause 直接分发），留给公共接口的契约 */
static void aia_dispatch(void *frame)
{
    (void)frame;
}

static void aia_debug_dump(void)
{
    KLOG_SMP("[aia] external interrupts: not wired yet (APLIC/IMSIC TODO)\n");
}

static const irq_ops_t aia_irq_ops = {
    .dispatch = aia_dispatch,
    .enable = aia_enable,
    .set_priority = aia_set_priority,
    .secondary_init = NULL,
    .send_ipi = aia_send_ipi,
    .register_ipi = aia_register_ipi,
    .register_timer = aia_register_timer,
    .timer_enable = aia_timer_enable,
    .cpu_hw_id = NULL,
    .debug_dump = aia_debug_dump,
    .virt_supported = false,
};

static int aia_probe(const device_t *dev)
{
    (void)dev;
    irq_bind(&aia_irq_ops);

    /*
       一行说明「当前只用了一半」。K3 bring-up 阶段这条信息值得占用一行:
       否则以后看到 UART 收不到中断, 会先去查 UART 驱动。
    */
    KLOG_INFO("[aia] RISC-V AIA backend: timer/IPI only, APLIC/IMSIC external IRQs TODO\n");
    return 0;
}

DRIVER_ENTRY(driver_aia) = {
    .name = "aia",
    .cls = DRV_IRQ,
    .phase = DRV_PHASE_IRQ,
    .start_phase = DRV_PHASE_COUNT,
    .probe = aia_probe,
};
