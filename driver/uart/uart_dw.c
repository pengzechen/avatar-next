/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

#include "platform/platform_cfg.h"
#include "uart/uart_dw.h"
#include "types.h"
#include "mmio.h"
#include "mm/mm_vm.h"
#include "spinlock.h"
#include "klog.h"
#include "driver/time.h"
#include "driver/driver.h"
#include "driver/serial.h"
#include "driver/irq.h"
#include "barrier.h"

#ifndef DEVICE_UART_BASE_RAW
#define DEVICE_UART_BASE_RAW 0x10000000UL
#endif

#ifndef DEVICE_UART_REG_SHIFT
#define DEVICE_UART_REG_SHIFT 0
#endif

#ifndef DEVICE_MMIO_NEEDS_VMA
#define DEVICE_MMIO_NEEDS_VMA 0
#endif

#if ARCH_RISCV64 && defined(PLATFORM_SG2002)
static inline void sg2002_dbg_putc(char c)
{
    volatile unsigned char *uart = (volatile unsigned char *)(KERNEL_VMA + DEVICE_UART_BASE_RAW);
    while (!(uart[0x14] & 0x20))
        timer_spin(1);
    uart[0] = (unsigned char)c;
}
#else
static inline void sg2002_dbg_putc(char c)
{
    (void)c;
}
#endif

/* DW UART 模块内基地址（probe 从设备表设置；早期 boot 可能先设为物理地址） */
uintptr_t dw_uart_base = DEVICE_UART_BASE_RAW + (DEVICE_MMIO_NEEDS_VMA ? KERNEL_VMA : 0UL);
uint8_t dw_uart_reg_shift = DEVICE_UART_REG_SHIFT; /* 0=字节寻址(QEMU); 2=4字节MMIO(SG2002) */

/* #include "irq.h" */
/* WFI：在等待中断时让出 CPU, 若架构未定义则用 nop 代替 */
#ifndef WFI
#define WFI() asm volatile("wfi" ::: "memory")
#endif

#define DW_UART_TX_BUFFER_SIZE 1024
#define DW_UART_RX_BUFFER_SIZE 1024

typedef struct {
    char buffer[DW_UART_TX_BUFFER_SIZE];
    volatile uint32_t head, tail, count;
    spinlock_noirq_t lock;
} dw_uart_buffer_t;

static dw_uart_buffer_t tx_buffer = { 0 };
static dw_uart_buffer_t rx_buffer = { 0 };
static volatile bool dw_uart_initialized = false;
/* RX 中断模式：硬件 IER.RDI + GIC 已接好，getchar 走 rx_buffer。 */
static volatile bool dw_uart_irq_mode = false;
/* 缓冲区/锁/FIFO 已初始化（与“中断已接好”分开）。 */
static volatile bool dw_uart_hw_ready = false;

/* 调试计数器 */
static volatile uint32_t tx_irq_count = 0;
static volatile uint32_t rx_irq_count = 0;
static volatile uint32_t last_iir_value = 0; /* 记录最后一次IIR值 */
static volatile uint32_t tx_sent_total = 0;  /* 总共发送的字节数 */

static bool dw_uart_lsr_temt_ready(void *ctx);
static bool dw_uart_lsr_thre_ready(void *ctx);

static bool buffer_is_empty(dw_uart_buffer_t *buf)
{
    return buf->count == 0;
}
static bool buffer_is_full(dw_uart_buffer_t *buf)
{
    return buf->count >= DW_UART_TX_BUFFER_SIZE;
}
static bool buffer_put(dw_uart_buffer_t *buf, char c)
{
    if (buffer_is_full(buf))
        return false;
    buf->buffer[buf->head] = c;
    buf->head = (buf->head + 1) % DW_UART_TX_BUFFER_SIZE;
    buf->count++;
    return true;
}
static bool buffer_get(dw_uart_buffer_t *buf, char *c)
{
    if (buffer_is_empty(buf))
        return false;
    *c = buf->buffer[buf->tail];
    buf->tail = (buf->tail + 1) % DW_UART_TX_BUFFER_SIZE;
    buf->count--;
    return true;
}

/* DW_UART_THR 空了, 可以写入新数据时, 硬件会置位 */
static bool __attribute__((unused)) dw_uart_tx_ready(void)
{
    return (dw_reg_r8(DW_UART_LSR) & DW_UART_LSR_THRE) != 0;
}

/* DW_UART_RBR 中的数据可读了, 硬件给他置位 */
static bool dw_uart_rx_ready(void)
{
    return (dw_reg_r8(DW_UART_LSR) & DW_UART_LSR_DR) != 0;
}

static bool dw_uart_lsr_temt_ready(void *ctx)
{
    (void)ctx;
    return (dw_reg_r8(DW_UART_LSR) & DW_UART_LSR_TEMT) != 0;
}

static bool dw_uart_lsr_thre_ready(void *ctx)
{
    (void)ctx;
    return (dw_reg_r8(DW_UART_LSR) & DW_UART_LSR_THRE) != 0;
}

/* 启用发送中断, 我有数据可以发送了 */
static void dw_uart_enable_tx_interrupt(void)
{
    uint8_t ier = dw_reg_r8(DW_UART_IER);
    if (!(ier & DW_UART_IER_THRI)) {
        /* 只在真正需要启用时才打印(避免重复启用的噪音) */
    }
    ier |= DW_UART_IER_THRI;
    dw_reg_w8(ier, DW_UART_IER);
}

/* 禁用发送中断, 我已经没有数据可以发送了 */
static void dw_uart_disable_tx_interrupt(void)
{
    uint8_t ier = dw_reg_r8(DW_UART_IER);
    ier &= ~DW_UART_IER_THRI;
    dw_reg_w8(ier, DW_UART_IER);
}

/* 启用接收中断, 我准备好接收数据了 */
static void dw_uart_enable_rx_interrupt(void)
{
    uint8_t ier = dw_reg_r8(DW_UART_IER);
    ier |= DW_UART_IER_RDI;
    dw_reg_w8(ier, DW_UART_IER);
}

/* 硬件 RX FIFO -> 软件环。调用者必须持有 rx_buffer.lock。
   环满也要继续读硬件，否则电平中断永远不撤。 */
static uint32_t dw_uart_rx_drain_locked(void)
{
    uint32_t moved = 0;

    while (dw_uart_rx_ready()) {
        char c = (char)dw_reg_r8(DW_UART_RBR);
        if (buffer_put(&rx_buffer, c))
            moved++;
    }

    return moved;
}

/*
   RX IRQ handler：只搬字节，不打日志、不碰 tty/任务、不碰 TX 中断。
   16550 的 IIR 一次只报一个最高优先级源；循环到“无中断 pending”为止。
*/
static void dw_uart_irq_handler(void *frame, void *ctx)
{
    (void)frame;
    (void)ctx;

    for (int i = 0; i < 16; i++) {
        uint8_t iir = dw_reg_r8(DW_UART_IIR);
        last_iir_value = iir;

        if (iir & 0x1) /* bit0=1: no interrupt pending */
            break;

        switch (iir & 0x0E) {
        case 0x04: /* received data available */
        case 0x0C: /* character timeout */
        {
            uint64_t flags;
            spin_lock_irqsave(&rx_buffer.lock, &flags);
            rx_irq_count++;
            (void)dw_uart_rx_drain_locked();
            spin_unlock_irqrestore(&rx_buffer.lock, flags);
            break;
        }
        case 0x06: /* receiver line status: read LSR to clear */
            (void)dw_reg_r8(DW_UART_LSR);
            break;
        case 0x02: /* THRE: TX 中断本驱动不启用，防御性关掉 */
            dw_uart_disable_tx_interrupt();
            break;
        case 0x00: /* modem status */
            (void)dw_reg_r8(DW_UART_MSR);
            break;
        default:
            return;
        }
    }
}

/*
   dw_uart_wait_idle - 等待 UART 发送器空闲

   检查 LSR.TEMT (bit 6): 发送器完全空(TX Holding + TX Shift Register 均空)
   适用于标准 16550 / QEMU ns16550(byte-addressed, reg-shift=0)
*/
static void dw_uart_wait_idle(void)
{
    if (timer_poll_until(dw_uart_lsr_temt_ready, NULL, 100000U, 1) == 0)
        return;
    /* 超时也继续, 避免卡死 */
}

void dw_uart_early_init(void)
{
#if defined(PLATFORM_K3)
    /*
       K3：完全不碰 UART。U-Boot 已经把它配成 115200 并在用它；这里写
       FCR(CLEAR_XMIT) 会把 U-Boot 还没发完的 "## Starting application..."
       连同早期打点一起从 FIFO 清掉，现象是串口正好断在半行上。
       （实测 K3 的 FIFO/中断状态由 U-Boot 配好即可轮询收发，不需要重配。）
    */
    return;
#else
    /* 基址/reg_shift 由 probe 从设备表设置（或 vm_early 的早期覆盖） */

    /*
       OpenSBI (或 QEMU) 已经完成波特率和帧格式的配置,
       这里只需：
         1. 关闭中断(轮询模式)
         2. 使能 FIFO 并清空收发缓冲
       不要碰 DLAB/DLL/DLM, 否则会改变波特率导致乱码。
    */

    /* 等待 UART 空闲后再配置, 避免丢失正在发送的数据 */
    dw_uart_wait_idle();

    /* 关闭所有中断 */
    dw_reg_w8(0, DW_UART_IER);

    /* 使能 FIFO 并清空收发缓冲 */
    dw_reg_w8(DW_UART_FCR_ENABLE_FIFO | DW_UART_FCR_CLEAR_RCVR | DW_UART_FCR_CLEAR_XMIT, DW_UART_FCR);
#endif /* !PLATFORM_K3 */
}

void dw_uart_init(void)
{
    if (dw_uart_hw_ready)
        return;

    spinlock_irq_init(&tx_buffer.lock);
    spinlock_irq_init(&rx_buffer.lock);

    tx_buffer.head = tx_buffer.tail = tx_buffer.count = 0;
    rx_buffer.head = rx_buffer.tail = rx_buffer.count = 0;

    /* 等待 UART 空闲后再配置, 避免丢失正在发送的数据 */
    dw_uart_wait_idle();

    /* 关闭所有中断；RX 中断等 start 阶段注册好 GIC 后再开 */
    dw_reg_w8(0, DW_UART_IER);

    /* 使能 FIFO 并清空收发队列(不改波特率, OpenSBI 已配好) */
    dw_reg_w8(DW_UART_FCR_ENABLE_FIFO | DW_UART_FCR_CLEAR_RCVR | DW_UART_FCR_CLEAR_XMIT, DW_UART_FCR);

    dw_uart_hw_ready = true;
    KLOG_UART("DWC UART hardware initialized (RX IRQ armed by start)\n");
}

static const serial_ops_t dw_uart_serial_ops = {
    .putc = dw_uart_putchar,
    .puts = dw_uart_putstr,
    .getc = dw_uart_getchar,
    .getc_nb = dw_uart_getchar_nb,
    .rx_ready = dw_uart_rx_available,
};

static int dw_uart_probe(const device_t *dev)
{
    const serial_cfg_t *cfg = dev->cfg;

    dw_uart_base = device_mmio(cfg->base);
    dw_uart_reg_shift = (uint8_t)cfg->reg_shift;
    serial_bind(&dw_uart_serial_ops);
    dw_uart_early_init();
    return 0;
}

static int dw_uart_start(const device_t *dev)
{
    const serial_cfg_t *cfg = dev ? (const serial_cfg_t *)dev->cfg : NULL;

    if (!cfg || !cfg->irq_mode || cfg->irq == 0)
        return 0;
    if (dw_uart_irq_mode)
        return 0;

    dw_uart_init();

    if (!irq_available()) {
        KLOG_WARN("dw-uart: no IRQ controller; RX stays polled\n");
        return 0;
    }

    if (irq_register(cfg->irq, dw_uart_irq_handler, NULL) != 0) {
        KLOG_WARN("dw-uart: irq_register(%u) failed; RX stays polled\n", cfg->irq);
        return 0;
    }

    /* SPI 默认可能没有目标 CPU；UART 控制台放 CPU0（BSP）。 */
    if (irq_set_target(cfg->irq, 1U) != 0)
        KLOG_WARN("dw-uart: irq_set_target(%u) failed; using default\n", cfg->irq);
    (void)irq_set_priority(cfg->irq, 0xA0U);

    /* 注册好之后再清/搬 FIFO，避免这段窗口里的输入丢失。 */
    uint64_t flags;
    spin_lock_irqsave(&rx_buffer.lock, &flags);
    (void)dw_uart_rx_drain_locked();
    spin_unlock_irqrestore(&rx_buffer.lock, flags);

    dw_uart_enable_rx_interrupt();

    if (irq_enable(cfg->irq, true) != 0) {
        dw_reg_w8(0, DW_UART_IER);
        KLOG_WARN("dw-uart: irq_enable(%u) failed; RX stays polled\n", cfg->irq);
        return 0;
    }

    barrier_release();
    dw_uart_irq_mode = true;

    KLOG_INFO("[uart] dw-uart RX IRQ mode, irq=%u target=cpu0\n", cfg->irq);
    return 0;
}

DRIVER_ENTRY(driver_dw_uart) = {
    .name = "dw-uart",
    .cls = DRV_SERIAL,
    .phase = DRV_PHASE_EARLY,
    .start_phase = DRV_PHASE_IRQ,
    .probe = dw_uart_probe,
    .start = dw_uart_start,
};

bool dw_uart_putchar_nb(char c)
{
    if (!dw_uart_initialized)
        return false;

    uint64_t flags;
    spin_lock_irqsave(&tx_buffer.lock, &flags);
    bool success = false;
    bool need_tx_int = false;

    /* 处理换行：如果是 '\n', 先尝试发送 '\r' */
    if (c == '\n') {
        if (!buffer_put(&tx_buffer, '\r')) {
            /* 缓冲区满, 连 '\r' 都放不下 */
            spin_unlock_irqrestore(&tx_buffer.lock, flags);
            return false;
        }
        need_tx_int = true;
    }

    /* 尝试放入字符到缓冲区 */
    success = buffer_put(&tx_buffer, c);
    if (success) {
        need_tx_int = true;
    }

    /* 如果有数据入队, 启用 TX 中断 */
    if (need_tx_int) {
        dw_uart_enable_tx_interrupt();
    }

    spin_unlock_irqrestore(&tx_buffer.lock, flags);
    return success;
}

bool dw_uart_getchar_nb(char *c)
{
    if (!dw_uart_irq_mode)
        return false;
    uint64_t flags;
    spin_lock_irqsave(&rx_buffer.lock, &flags);
    bool success = buffer_get(&rx_buffer, c);
    spin_unlock_irqrestore(&rx_buffer.lock, flags);
    return success;
}

/*
   early init 的时候会阻塞到发送完成 (等待时间未知)
   int init 后会使用缓冲区和中断, 一次失败仍会多次尝试 (可以设置重试次数)
*/
/*
   等 THRE，但**有上限**：LSR 读不到（UART 型号/访问宽度不对）时不能让
   整个内核在第一行日志上自旋死。超时就直接写，115200 下 klog 的输出
   速率远低于 FIFO 排空速率。
*/
static bool dw_uart_wait_thre(void)
{
    for (uint32_t i = 0; i < 200000U; i++) {
        if (dw_uart_lsr_thre_ready(NULL))
            return true;
        timer_spin(1);
    }
    return false;
}

void dw_uart_putchar(char c)
{
#if ARCH_RISCV64 && defined(PLATFORM_SG2002)
    if (c == '\n')
        sg2002_dbg_putc('\r');
    sg2002_dbg_putc(c);
    return;
#endif

    /* 如果 UART 尚未初始化, 直接写寄存器(阻塞模式) */
    if (!dw_uart_initialized) {
        /* 如果是 '\n', 先发送 '\r' */
        if (c == '\n') {
            dw_uart_wait_thre();
            dw_reg_w8('\r', DW_UART_THR);
        }

        /* 等待并发送字符（超时也继续） */
        dw_uart_wait_thre();
        dw_reg_w8((uint8_t)c, DW_UART_THR);
        return;
    }

    /* 已初始化：先尝试非阻塞发送 */
    if (dw_uart_putchar_nb(c))
        return;

    /* 缓冲区满, 重试若干次 */
    for (int retry = 0; retry < 10000; retry++) {
        if (dw_uart_putchar_nb(c))
            return;
        /* 短暂延迟, 让中断有机会发送数据 */
        timer_spin(100);
    }

    /* 超时仍然失败, 丢弃字符 */
    logger_warn("DWC UART TX buffer full, dropping character\n");
}

/*
   early init 的时候会阻塞到接收数据 (等待时间未知)
   int init 后会使用缓冲区和中断, 如果无数据则睡眠 WFI
*/
char dw_uart_getchar(void)
{
    char c;

    /* RX 中断模式：从软件环取；否则直接轮询硬件 */
    if (dw_uart_irq_mode) {
        while (!dw_uart_getchar_nb(&c)) {
            /* 等待数据到来 */
            WFI();
        }
        return c;
    }

    /*
       否则直接轮询硬件(early init 模式或未初始化)
       等待数据可用
    */
    while (!(dw_reg_r8(DW_UART_LSR) & DW_UART_LSR_DR)) {
        timer_spin(1);
    }

    return (char)dw_reg_r8(DW_UART_RBR);
}

void dw_uart_putstr(const char *str)
{
    while (*str)
        dw_uart_putchar(*str++);
}

/* ================= 其它辅助函数 ================= */

/*
    软件缓冲区 → [中断] → THR → TSR → 串口线
        ↑                    ↑      ↑
    第一阶段检查          THRE   TEMT (第二阶段检查)
*/
void dw_uart_flush(void)
{
    if (!dw_uart_initialized)
        return;

    /* 第一阶段：等待软件缓冲区为空 */
    for (int timeout = 100000; timeout > 0; timeout--) {
        uint64_t flags;
        spin_lock_irqsave(&tx_buffer.lock, &flags);
        bool empty = buffer_is_empty(&tx_buffer);
        spin_unlock_irqrestore(&tx_buffer.lock, flags);

        if (empty)
            break;

        timer_spin(10);
    }

    /*
       第二阶段：等待硬件发送完成(THR 和 TSR 都为空)
       TEMT (Transmitter Empty) 位表示发送器完全空闲
    */
    for (int timeout = 10000; timeout > 0; timeout--) {
        uint32_t lsr = dw_reg_r8(DW_UART_LSR);
        if (lsr & DW_UART_LSR_TEMT)
            break;

        timer_spin(10);
    }
}

bool dw_uart_rx_available(void)
{
    if (!dw_uart_irq_mode)
        /* 轮询模式：直接查 LSR 硬件寄存器(数据不经软件环) */
        return dw_uart_rx_ready();
    uint64_t flags;
    spin_lock_irqsave(&rx_buffer.lock, &flags);
    bool available = !buffer_is_empty(&rx_buffer);
    spin_unlock_irqrestore(&rx_buffer.lock, flags);
    return available;
}

/* ================= Debug Functions ================= */

uint32_t dw_uart_tx_buffer_usage(void)
{
    if (!dw_uart_initialized)
        return 0;
    uint64_t flags;
    spin_lock_irqsave(&tx_buffer.lock, &flags);
    uint32_t usage = tx_buffer.count;
    spin_unlock_irqrestore(&tx_buffer.lock, flags);
    return usage;
}

void dw_uart_get_stats(uint32_t *tx_irqs, uint32_t *rx_irqs, uint32_t *tx_usage, uint32_t *rx_usage)
{
    if (tx_irqs)
        *tx_irqs = tx_irq_count;
    if (rx_irqs)
        *rx_irqs = rx_irq_count;
    if (tx_usage)
        *tx_usage = dw_uart_tx_buffer_usage();
    if (rx_usage) {
        uint64_t flags;
        spin_lock_irqsave(&rx_buffer.lock, &flags);
        *rx_usage = rx_buffer.count;
        spin_unlock_irqrestore(&rx_buffer.lock, flags);
    }
}

/* 调试函数：检查TX中断是否启用 */
bool dw_uart_is_tx_interrupt_enabled(void)
{
    uint32_t ier = read32((void *)DW_UART_IER);
    return (ier & DW_UART_IER_THRI) != 0;
}

/* 调试函数：获取最后一次IIR值 */
uint32_t dw_uart_get_last_iir(void)
{
    return last_iir_value;
}

/* 调试函数：获取总共发送的字节数 */
uint32_t dw_uart_get_tx_sent_total(void)
{
    return tx_sent_total;
}
