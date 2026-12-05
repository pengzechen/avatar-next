/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   driver/blk/dwmmc.c — RK3588 SD 卡驱动（DesignWare MMC, PIO 轮询）

   RK3588 的 SD 控制器在 0xfe2c0000，是 DesignWare MMC（dw_mmc），
   不是 SDHCI。U-Boot 的 `mmc@fe2c0000: 1 (SD)` 用的也是
   `rockchip_rk3288_dw_m`，所以 sdblk.c 那套 SDHCI 寄存器在这里不适用，
   需要单独的 dw_mmc 后端。

   设计取舍（第一阶段）：
     - 纯 PIO + 轮询，不注册中断、不用 IDMAC
       根文件系统的 I/O 是 1 KiB~4 KiB 的块请求，PIO 足够把驱动先跑通；
       IDMAC 可以后续再加，先保证正确性和可调试性。
     - 4-bit 总线，25 MHz 默认速度
       U-Boot 已经把时钟/引脚/电源初始化好，并把卡切到 4-bit HS。
       本驱动复位控制器、用 CMD0 重新初始化卡，然后回到 25 MHz
       （SD 默认速度上限）。50 MHz/HS 需要 CMD6 和相位校准，留到后续。
     - 依赖 U-Boot 留下的 CIU 时钟（50 MHz）
       RK3588 的 SD 时钟由 SCMI 固件管理，内核没有 SCMI 客户端。
       U-Boot 已经把 ciu 时钟设成 50 MHz，本驱动只改 CLKDIV，
       不碰 CRU/SCMI；CLKDIV=0 时卡时钟就是 50 MHz。
     - 卡检测读 CDETECT；不对 vcc 轨做电源管理
       U-Boot 已经把 vcc3v3_sd 打开并保持，重启内核不会掉电。

   参考：
     - Linux drivers/mmc/host/dw_mmc.c / dw_mmc.h（寄存器与命令序列）
     - U-Boot drivers/mmc/dw_mmc.c + rockchip_dw_mmc.c
*/

#include "types.h"
#include "mmio.h"
#include "klog.h"
#include "string.h"
#include "platform/platform_cfg.h"
#include "driver/driver.h"
#include "driver/block.h"
#include "driver/time.h"
#include "spinlock.h"

/* ── DesignWare MMC 寄存器（相对 sd_base）──────────────────────────── */
#define DWMMC_CTRL       0x000
#define DWMMC_PWREN      0x004
#define DWMMC_CLKDIV     0x008
#define DWMMC_CLKSRC     0x00C
#define DWMMC_CLKENA     0x010
#define DWMMC_TMOUT      0x014
#define DWMMC_CTYPE      0x018
#define DWMMC_BLKSIZ     0x01C
#define DWMMC_BYTCNT     0x020
#define DWMMC_INTMASK    0x024
#define DWMMC_CMDARG     0x028
#define DWMMC_CMD        0x02C
#define DWMMC_RESP0      0x030
#define DWMMC_RESP1      0x034
#define DWMMC_RESP2      0x038
#define DWMMC_RESP3      0x03C
#define DWMMC_MINTSTS    0x040
#define DWMMC_RINTSTS    0x044
#define DWMMC_STATUS     0x048
#define DWMMC_FIFOTH     0x04C
#define DWMMC_CDETECT    0x050
#define DWMMC_WRTPRT     0x054
#define DWMMC_TCBCNT     0x05C
#define DWMMC_TBBCNT     0x060
#define DWMMC_DEBNCE     0x064
#define DWMMC_USRID      0x068
#define DWMMC_RST_N      0x078
#define DWMMC_BMOD       0x080

/* FIFO 数据口：dw_mmc 的 32-bit FIFO 在 0x100；240A 变体是 0x200。
   RK3588 的 DT `fifo-depth = <0x100>`，按 32-bit FIFO 处理 0x100。 */
#ifndef DWMMC_DATA_OFFSET
#define DWMMC_DATA_OFFSET 0x200
#endif
#define DWMMC_DATA (DWMMC_DATA_OFFSET)

/* ── CTRL ──────────────────────────────────────────────────────────── */
#define CTRL_RESET       (1U << 0)
#define CTRL_FIFO_RESET  (1U << 1)
#define CTRL_DMA_RESET   (1U << 2)
#define CTRL_INT_ENABLE  (1U << 4)
#define CTRL_DMA_ENABLE  (1U << 5)
#define CTRL_USE_IDMAC   (1U << 25)
#define CTRL_ALL_RESET   (CTRL_RESET | CTRL_FIFO_RESET | CTRL_DMA_RESET)

/* ── CLKENA ────────────────────────────────────────────────────────── */
#define CLKENA_ENABLE  (1U << 0)
#define CLKENA_LOW_PWR (1U << 16)

/* ── CTYPE ─────────────────────────────────────────────────────────── */
#define CTYPE_1BIT 0U
#define CTYPE_4BIT (1U << 0)
#define CTYPE_8BIT (1U << 16)

/* ── RINTSTS / MINTSTS ─────────────────────────────────────────────── */
#define INT_CD        (1U << 0)
#define INT_RESP_ERR  (1U << 1)
#define INT_CMD_DONE  (1U << 2)
#define INT_DATA_OVER (1U << 3)
#define INT_TXDR      (1U << 4)
#define INT_RXDR      (1U << 5)
#define INT_RCRC      (1U << 6)
#define INT_DCRC      (1U << 7)
#define INT_RTO       (1U << 8)
#define INT_DRTO      (1U << 9)
#define INT_HTO       (1U << 10)
#define INT_FRUN      (1U << 11)
#define INT_HLE       (1U << 12)
#define INT_SBE       (1U << 13)
#define INT_ACD       (1U << 14)
#define INT_EBE       (1U << 15)
#define INT_ERROR     0x0000BFC2U /* 与 Linux SDMMC_INT_ERROR 一致 */

/* STATUS */
#define STATUS_BUSY  (1U << 9)
#define STATUS_FCNT_SHIFT 17
#define STATUS_FCNT_MASK  0x1FFFU

/* CMD */
#define CMD_START        (1U << 31)
#define CMD_USE_HOLD_REG (1U << 29)
#define CMD_VOLT_SWITCH  (1U << 28)
#define CMD_UPD_CLK      (1U << 21)
#define CMD_INIT         (1U << 15)
#define CMD_STOP         (1U << 14)
#define CMD_PRV_DAT_WAIT (1U << 13)
#define CMD_SEND_STOP    (1U << 12)
#define CMD_STRM_MODE    (1U << 11)
#define CMD_DAT_WR       (1U << 10)
#define CMD_DAT_EXP      (1U << 9)
#define CMD_RESP_CRC     (1U << 8)
#define CMD_RESP_LONG    (1U << 7)
#define CMD_RESP_EXP     (1U << 6)
#define CMD_INDX(n)      ((n) & 0x3FU)

#define SDMMC_CMD_R1  (CMD_RESP_EXP | CMD_RESP_CRC | CMD_USE_HOLD_REG)
#define SDMMC_CMD_R1B (CMD_RESP_EXP | CMD_RESP_CRC | CMD_PRV_DAT_WAIT | CMD_USE_HOLD_REG)
#define SDMMC_CMD_R2  (CMD_RESP_EXP | CMD_RESP_LONG | CMD_RESP_CRC | CMD_USE_HOLD_REG)
#define SDMMC_CMD_R3  (CMD_RESP_EXP | CMD_USE_HOLD_REG)

/* FIFOTH: MSIZE=2 (8 transfers), RX watermark 127, TX watermark 128 */
#define FIFO_DEPTH 256U
#define FIFOTH_VAL ((2U << 28) | ((FIFO_DEPTH / 2 - 1) << 16) | (FIFO_DEPTH / 2))

#define DWMMC_BLOCK_SIZE 512U
#define DWMMC_MAX_RETRY  1000

/* 默认 CIU 时钟：RK3588 U-Boot 把 SDMMC ciu 时钟设成 50 MHz。
   platform.conf 的 sdmmc.bus_hz 可以覆盖。 */
#define DWMMC_DEFAULT_BUS_HZ 50000000U

/* 目标速度 */
#define DWMMC_INIT_HZ 400000U
#define DWMMC_WORK_HZ 25000000U
#define DWMMC_HS_HZ 50000000U

/* 编译期开关：1=注册为根块设备；0=只做初始化/读自检（Bring-up 用） */
#ifndef DWMMC_ROOT
#define DWMMC_ROOT 1
#endif

/* Bring-up 写测试：往 GPT 分区之后的空闲区写 8 个扇区再读回校验。
   只在 DWMMC_TEST=1 且显式打开 DWMMC_TEST_WRITE=1 时编译。 */
#define DWMMC_TEST_WRITE_LBA 60500000U

static spinlock_t g_dwmmc_lock = SPINLOCK_INIT;

static struct {
    uintptr_t base;
    uint32_t bus_hz;
    uint32_t rca;
    uint8_t csd_structure;
    uint64_t capacity;
    bool block_addressed; /* CSD v2+: CMD 参数是块地址 */
    bool initialized;
} g_dwmmc;

/* ── MMIO 助手 ─────────────────────────────────────────────────────── */
static inline uint32_t dwmmc_rd(uint32_t off)
{
    return read32((const volatile void *)(g_dwmmc.base + off));
}

static inline void dwmmc_wr(uint32_t off, uint32_t v)
{
    write32(v, (volatile void *)(g_dwmmc.base + off));
}

static inline void dwmmc_clear_irq(void)
{
    dwmmc_wr(DWMMC_RINTSTS, 0xFFFFFFFFU);
}

static inline bool dwmmc_irq_error(uint32_t sts)
{
    return (sts & INT_ERROR) != 0;
}

static const char *dwmmc_err_name(uint32_t sts)
{
    if (sts & INT_RESP_ERR)
        return "RESP_ERR";
    if (sts & INT_RCRC)
        return "RCRC";
    if (sts & INT_DCRC)
        return "DCRC";
    if (sts & INT_RTO)
        return "RTO";
    if (sts & INT_DRTO)
        return "DRTO";
    if (sts & INT_HTO)
        return "HTO";
    if (sts & INT_FRUN)
        return "FRUN";
    if (sts & INT_HLE)
        return "HLE";
    if (sts & INT_SBE)
        return "SBE";
    if (sts & INT_EBE)
        return "EBE";
    return "ERROR";
}

/* 带超时的寄存器轮询。返回 false 表示超时。 */
static bool dwmmc_wait_clear(uint32_t off, uint32_t mask, uint32_t timeout_ms)
{
    uint64_t deadline = timer_get_uptime_ms() + timeout_ms;
    while (dwmmc_rd(off) & mask) {
        if (timer_get_uptime_ms() >= deadline)
            return false;
        timer_spin(16);
    }
    return true;
}

/* ── 控制器复位 / 时钟 ─────────────────────────────────────────────── */

static int dwmmc_reset_controller(void)
{
    dwmmc_wr(DWMMC_CTRL, CTRL_RESET);
    if (!dwmmc_wait_clear(DWMMC_CTRL, CTRL_RESET, 100)) {
        KLOG_ERROR("[dwmmc] controller reset timeout\n");
        return -1;
    }

    dwmmc_wr(DWMMC_CTRL, CTRL_FIFO_RESET | CTRL_DMA_RESET);
    if (!dwmmc_wait_clear(DWMMC_CTRL, CTRL_FIFO_RESET | CTRL_DMA_RESET, 100)) {
        KLOG_ERROR("[dwmmc] fifo/dma reset timeout\n");
        return -1;
    }

    /* PIO 模式：不使能 DMA / IDMAC / 中断 */
    dwmmc_wr(DWMMC_CTRL, 0);
    return 0;
}

/* 发一条“只更新时钟寄存器”的命令（CMD 寄存器 bit21）。 */
static int dwmmc_update_clock(void)
{
    if (!dwmmc_wait_clear(DWMMC_CMD, CMD_START, 100)) {
        KLOG_ERROR("[dwmmc] CMD register stuck before clock update\n");
        return -1;
    }
    dwmmc_wr(DWMMC_CMD, CMD_UPD_CLK | CMD_PRV_DAT_WAIT | CMD_START);
    if (!dwmmc_wait_clear(DWMMC_CMD, CMD_START, 100)) {
        KLOG_ERROR("[dwmmc] clock update timeout\n");
        return -1;
    }
    return 0;
}

/*
   卡时钟 = bus_hz / (2 * (CLKDIV + 1))；CLKDIV=0 时等于 bus_hz。
   与 Linux dw_mci_setup_bus() 的公式一致：
       div = bus_hz / clock
       div = DIV_ROUND_UP(div, 2)
       actual = (bus_hz / div) >> 1
*/
static uint32_t dwmmc_div_for(uint32_t clock)
{
    uint32_t div;

    if (clock == 0)
        return 0;
    if (g_dwmmc.bus_hz <= clock)
        return 0;

    div = g_dwmmc.bus_hz / clock;
    if (g_dwmmc.bus_hz % clock)
        div++;
    div = (div + 1) / 2;
    if (div > 255)
        div = 255;
    return div;
}

static int dwmmc_set_clock_div(uint32_t div)
{
    /* 先关时钟，改分频，再打开 */
    dwmmc_wr(DWMMC_CLKENA, 0);
    dwmmc_wr(DWMMC_CLKSRC, 0);
    if (dwmmc_update_clock() != 0)
        return -1;

    dwmmc_wr(DWMMC_CLKDIV, div);
    if (dwmmc_update_clock() != 0)
        return -1;

    /* bit0=enable；bit16=low-power（与 U-Boot 的 0x00010001 对齐） */
    dwmmc_wr(DWMMC_CLKENA, CLKENA_ENABLE | CLKENA_LOW_PWR);
    if (dwmmc_update_clock() != 0)
        return -1;

    return 0;
}

static int dwmmc_set_clock(uint32_t clock_hz)
{
    return dwmmc_set_clock_div(dwmmc_div_for(clock_hz));
}

/* ── 命令发送 ──────────────────────────────────────────────────────── */

static int dwmmc_send_cmd(uint32_t idx, uint32_t arg, uint32_t flags, uint32_t resp[4])
{
    uint32_t sts;

    if (!dwmmc_wait_clear(DWMMC_CMD, CMD_START, 100)) {
        KLOG_ERROR("[dwmmc] previous command still busy\n");
        return -1;
    }

    dwmmc_clear_irq();
    dwmmc_wr(DWMMC_CMDARG, arg);
    dwmmc_wr(DWMMC_CMD, CMD_START | CMD_INDX(idx) | flags);

    /* CMD 寄存器 START 位自清表示命令已被控制器接受 */
    if (!dwmmc_wait_clear(DWMMC_CMD, CMD_START, 500)) {
        KLOG_ERROR("[dwmmc] CMD%u not accepted (cmd=0x%08x)\n", idx, dwmmc_rd(DWMMC_CMD));
        return -1;
    }

    /* 等命令完成或错误。轮询 RINTSTS。 */
    uint64_t deadline = timer_get_uptime_ms() + 1000;
    for (;;) {
        sts = dwmmc_rd(DWMMC_RINTSTS);
        if (dwmmc_irq_error(sts)) {
            KLOG_ERROR("[dwmmc] CMD%u %s (rintsts=0x%08x)\n", idx, dwmmc_err_name(sts), sts);
            dwmmc_clear_irq();
            return -1;
        }
        if (sts & INT_CMD_DONE)
            break;
        if (timer_get_uptime_ms() >= deadline) {
            KLOG_ERROR("[dwmmc] CMD%u timeout (rintsts=0x%08x status=0x%08x)\n", idx, sts,
                       dwmmc_rd(DWMMC_STATUS));
            dwmmc_clear_irq();
            return -1;
        }
        timer_spin(16);
    }

    if (resp) {
        resp[0] = dwmmc_rd(DWMMC_RESP0);
        resp[1] = dwmmc_rd(DWMMC_RESP1);
        resp[2] = dwmmc_rd(DWMMC_RESP2);
        resp[3] = dwmmc_rd(DWMMC_RESP3);
    }

    /* CMD_DONE 之外可能还有 DATA_OVER/ACD 等，统一清掉 */
    dwmmc_wr(DWMMC_RINTSTS, sts & (INT_CMD_DONE | INT_DATA_OVER | INT_ACD | INT_RXDR | INT_TXDR));
    return 0;
}

/* 等待卡不再 busy（R1b 之后用） */
static int dwmmc_wait_not_busy(uint32_t timeout_ms)
{
    uint64_t deadline = timer_get_uptime_ms() + timeout_ms;
    while (dwmmc_rd(DWMMC_STATUS) & STATUS_BUSY) {
        if (timer_get_uptime_ms() >= deadline) {
            KLOG_ERROR("[dwmmc] card busy timeout\n");
            return -1;
        }
        timer_spin(64);
    }
    return 0;
}

/* ── PIO 数据传输 ──────────────────────────────────────────────────── */

static int dwmmc_pio_transfer(uint8_t *buf, uint32_t bytes, bool read)
{
    uint32_t done = 0;
    uint64_t deadline = timer_get_uptime_ms() + 5000;

    while (done < bytes) {
        uint32_t rint = dwmmc_rd(DWMMC_RINTSTS);
        uint32_t status = dwmmc_rd(DWMMC_STATUS);
        uint32_t fcnt = (status >> STATUS_FCNT_SHIFT) & STATUS_FCNT_MASK;

        if (dwmmc_irq_error(rint)) {
            KLOG_ERROR("[dwmmc] data %s error: %s (rintsts=0x%08x)\n", read ? "read" : "write",
                       dwmmc_err_name(rint), rint);
            dwmmc_clear_irq();
            return -1;
        }

        if (read) {
            if (fcnt) {
                uint32_t words = (bytes - done) / 4;
                if (words > fcnt)
                    words = fcnt;
                for (uint32_t i = 0; i < words; i++) {
                    uint32_t v = read32_relaxed((const volatile void *)(g_dwmmc.base + DWMMC_DATA));
                    buf[0] = (uint8_t)v;
                    buf[1] = (uint8_t)(v >> 8);
                    buf[2] = (uint8_t)(v >> 16);
                    buf[3] = (uint8_t)(v >> 24);
                    buf += 4;
                }
                done += words * 4;
                dwmmc_wr(DWMMC_RINTSTS, INT_RXDR);
                continue;
            }
            if (rint & INT_DATA_OVER) {
                if (done < bytes) {
                    KLOG_ERROR("[dwmmc] data over early: %u/%u bytes\n", done, bytes);
                    dwmmc_clear_irq();
                    return -1;
                }
                break;
            }
        } else {
            uint32_t free_words = FIFO_DEPTH - fcnt;
            if (free_words) {
                uint32_t words = (bytes - done) / 4;
                if (words > free_words)
                    words = free_words;
                for (uint32_t i = 0; i < words; i++) {
                    uint32_t v = (uint32_t)buf[0] | ((uint32_t)buf[1] << 8) |
                                 ((uint32_t)buf[2] << 16) | ((uint32_t)buf[3] << 24);
                    write32_relaxed(v, (volatile void *)(g_dwmmc.base + DWMMC_DATA));
                    buf += 4;
                }
                done += words * 4;
                dwmmc_wr(DWMMC_RINTSTS, INT_TXDR);
                continue;
            }
        }

        if (timer_get_uptime_ms() >= deadline) {
            KLOG_ERROR("[dwmmc] data %s timeout: %u/%u bytes, status=0x%08x\n",
                       read ? "read" : "write", done, bytes, status);
            dwmmc_clear_irq();
            return -1;
        }
        timer_spin(16);
    }

    /* 等 DATA_OVER（写方向要等 FIFO 刷到卡里） */
    deadline = timer_get_uptime_ms() + 5000;
    for (;;) {
        uint32_t rint = dwmmc_rd(DWMMC_RINTSTS);
        if (rint & INT_DATA_OVER) {
            /* 不在这里清 ACD/CMD_DONE：多块传输的 Auto CMD12 可能还没完成，
               留给 dwmmc_transfer() 里的 dwmmc_wait_auto_stop() 收尾。 */
            dwmmc_wr(DWMMC_RINTSTS, rint & (INT_DATA_OVER | INT_RXDR | INT_TXDR));
            break;
        }
        if (dwmmc_irq_error(rint)) {
            KLOG_ERROR("[dwmmc] data end %s: %s (rintsts=0x%08x)\n", read ? "read" : "write",
                       dwmmc_err_name(rint), rint);
            dwmmc_clear_irq();
            return -1;
        }
        if (timer_get_uptime_ms() >= deadline) {
            KLOG_ERROR("[dwmmc] DATA_OVER timeout (rintsts=0x%08x status=0x%08x)\n",
                       dwmmc_rd(DWMMC_RINTSTS), dwmmc_rd(DWMMC_STATUS));
            dwmmc_clear_irq();
            return -1;
        }
        timer_spin(64);
    }

    return 0;
}

/*
   多块传输（CMD18/CMD25 + SEND_STOP）结束后，DATA_OVER 只表示数据传完，
   控制器发出的 Auto CMD12 可能还在进行。此时如果立刻发下一条命令，卡还
   在 R1b busy / CMD 线上，实测表现为下一条 CMD25 直接 RTO，然后控制器
   卡在 "previous command still busy"。

   等 ACD（Auto Command Done）或 CMD_DONE，再等 STATUS.BUSY 清零。
*/
static int dwmmc_wait_auto_stop(void)
{
    uint64_t deadline = timer_get_uptime_ms() + 1000;

    for (;;) {
        uint32_t sts = dwmmc_rd(DWMMC_RINTSTS);
        if (dwmmc_irq_error(sts)) {
            KLOG_ERROR("[dwmmc] auto-stop %s (rintsts=0x%08x)\n", dwmmc_err_name(sts), sts);
            dwmmc_clear_irq();
            return -1;
        }
        if (sts & (INT_ACD | INT_CMD_DONE)) {
            dwmmc_wr(DWMMC_RINTSTS, INT_ACD | INT_CMD_DONE);
            break;
        }
        if (timer_get_uptime_ms() >= deadline) {
            KLOG_ERROR("[dwmmc] auto-stop timeout (rintsts=0x%08x status=0x%08x)\n", sts,
                       dwmmc_rd(DWMMC_STATUS));
            dwmmc_clear_irq();
            return -1;
        }
        timer_spin(32);
    }

    return dwmmc_wait_not_busy(1000);
}

static int dwmmc_transfer(uint32_t lba, void *buf, size_t count, bool read)
{
    uint32_t arg;
    uint32_t flags;
    uint32_t cmd;
    uint32_t bytes;

    if (!g_dwmmc.initialized || !buf || count == 0)
        return -1;
    if (count > 0xFFFFU)
        return -1;

    bytes = (uint32_t)count * DWMMC_BLOCK_SIZE;
    arg = g_dwmmc.block_addressed ? lba : lba * DWMMC_BLOCK_SIZE;

    flags = SDMMC_CMD_R1 | CMD_DAT_EXP | CMD_PRV_DAT_WAIT;
    if (!read)
        flags |= CMD_DAT_WR;
    if (count > 1)
        flags |= CMD_SEND_STOP;

    cmd = read ? (count == 1 ? 17U : 18U) : (count == 1 ? 24U : 25U);

    dwmmc_wr(DWMMC_BLKSIZ, DWMMC_BLOCK_SIZE);
    dwmmc_wr(DWMMC_BYTCNT, bytes);
    dwmmc_clear_irq();

    if (dwmmc_send_cmd(cmd, arg, flags, NULL) != 0)
        return -1;

    if (dwmmc_pio_transfer((uint8_t *)buf, bytes, read) != 0)
        return -1;

    /* 多块传输要收掉 Auto CMD12；写方向还要等卡退出 R1b busy */
    if (count > 1) {
        if (dwmmc_wait_auto_stop() != 0)
            return -1;
    } else if (!read) {
        if (dwmmc_wait_not_busy(1000) != 0)
            return -1;
    }

    return 0;
}

/* ── CSD 解析 ──────────────────────────────────────────────────────── */

/* 从 128-bit 响应里取 [start, start+size) 位（Linux UNSTUFF_BITS 同款） */
static uint32_t dwmmc_resp_bits(const uint32_t resp[4], int start, int size)
{
    uint32_t v = 0;
    for (int i = 0; i < size; i++) {
        int bit = start + i;
        if (resp[bit / 32] & (1U << (bit % 32)))
            v |= 1U << i;
    }
    return v;
}

static int dwmmc_parse_csd(const uint32_t resp[4])
{
    uint32_t csd_struct = dwmmc_resp_bits(resp, 126, 2);
    uint64_t cap = 0;

    g_dwmmc.csd_structure = (uint8_t)csd_struct;

    switch (csd_struct) {
    case 0: {
        /* SDSC: capacity = (c_size+1) * 2^(c_size_mult+2) * 2^read_bl_len */
        uint32_t c_size = dwmmc_resp_bits(resp, 62, 12);
        uint32_t c_size_mult = dwmmc_resp_bits(resp, 47, 3);
        uint32_t read_bl_len = dwmmc_resp_bits(resp, 80, 4);
        cap = ((uint64_t)c_size + 1) << (c_size_mult + 2 + read_bl_len);
        g_dwmmc.block_addressed = false;
        break;
    }
    case 1: {
        /* SDHC/SDXC: capacity = (c_size+1) * 512 KiB */
        uint32_t c_size = dwmmc_resp_bits(resp, 48, 22);
        cap = ((uint64_t)c_size + 1) * 512ULL * 1024ULL;
        g_dwmmc.block_addressed = true;
        break;
    }
    case 2: {
        /* SDUC: c_size 28-bit，单位同为 512 KiB */
        uint32_t c_size = dwmmc_resp_bits(resp, 48, 28);
        cap = ((uint64_t)c_size + 1) * 512ULL * 1024ULL;
        g_dwmmc.block_addressed = true;
        break;
    }
    default:
        KLOG_ERROR("[dwmmc] unsupported CSD structure %u\n", csd_struct);
        return -1;
    }

    if (cap == 0) {
        KLOG_ERROR("[dwmmc] CSD reports zero capacity\n");
        return -1;
    }

    g_dwmmc.capacity = cap;
    return 0;
}

/* ── 卡初始化 ──────────────────────────────────────────────────────── */

/*
   CMD6 (SWITCH_FUNC) 把卡切到 High Speed 模式，然后把卡时钟提到 50 MHz。
   返回 0 表示已经切到 50 MHz；-1 表示 CMD6/切换失败（调用方保持 25 MHz）。

   CMD6 的参数：mode=1 (set)，group1 (access mode) = 1 (high speed)，
   其余 function group 置 0xF 表示不改变：
       0x80FFFFF1
   返回 64 字节 switch status；status[13] bit1 表示支持 high speed。
*/
static int dwmmc_switch_high_speed(void)
{
    uint8_t status[64];
    uint32_t resp[4];

    dwmmc_wr(DWMMC_BLKSIZ, 64);
    dwmmc_wr(DWMMC_BYTCNT, 64);
    dwmmc_clear_irq();

    uint32_t flags = SDMMC_CMD_R1 | CMD_DAT_EXP | CMD_PRV_DAT_WAIT;
    if (dwmmc_send_cmd(6, 0x80FFFFF1U, flags, resp) != 0) {
        KLOG_WARN("[dwmmc] CMD6 (switch high-speed) failed\n");
        dwmmc_wr(DWMMC_BLKSIZ, DWMMC_BLOCK_SIZE);
        return -1;
    }
    if (dwmmc_pio_transfer(status, sizeof(status), true) != 0) {
        KLOG_WARN("[dwmmc] CMD6 switch status read failed\n");
        dwmmc_wr(DWMMC_BLKSIZ, DWMMC_BLOCK_SIZE);
        return -1;
    }
    dwmmc_wr(DWMMC_BLKSIZ, DWMMC_BLOCK_SIZE);

    if (!(status[13] & 0x02U)) {
        KLOG_INFO("[dwmmc] card does not advertise high-speed mode, stay 25 MHz\n");
        return -1;
    }

    if (dwmmc_set_clock(DWMMC_HS_HZ) != 0) {
        KLOG_WARN("[dwmmc] failed to set 50 MHz, stay 25 MHz\n");
        return -1;
    }

    KLOG_INFO("[dwmmc] high-speed mode: 50 MHz\n");
    return 0;
}

static int dwmmc_card_init(void)
{
    uint32_t resp[4] = { 0 };
    uint32_t ocr = 0;
    bool sdhc = false;

    /* 控制器复位后重新给卡上电 */
    dwmmc_wr(DWMMC_PWREN, 1);
    timer_delay_ms(2);

    dwmmc_wr(DWMMC_CTYPE, CTYPE_1BIT);
    dwmmc_wr(DWMMC_TMOUT, 0xFFFFFFFFU);
    dwmmc_wr(DWMMC_FIFOTH, FIFOTH_VAL);
    dwmmc_wr(DWMMC_INTMASK, 0);
    dwmmc_clear_irq();

    /*
       识别时钟：用最大分频 255。U-Boot 的 ciu 是 50 MHz 时约 97.6 kHz，
       即使实际 ciu 更高（例如 200 MHz）也只有约 390 kHz，仍在 SD 规范的
       100–400 kHz 识别窗口内。不直接按 400 kHz 算，避免 bus_hz 猜错时
       初始化时钟过快导致 CMD55/ACMD41 超时。
    */
    if (dwmmc_set_clock_div(255) != 0)
        return -1;

    KLOG_INFO("[dwmmc] init clk: bus=%u div=%u clkena=0x%08x ctrl=0x%08x cdetect=0x%08x\n",
              g_dwmmc.bus_hz, dwmmc_rd(DWMMC_CLKDIV), dwmmc_rd(DWMMC_CLKENA), dwmmc_rd(DWMMC_CTRL),
              dwmmc_rd(DWMMC_CDETECT));

    /* CMD0: GO_IDLE_STATE（无响应，需要 STOP 位） */
    if (dwmmc_send_cmd(0, 0, CMD_STOP | CMD_USE_HOLD_REG, NULL) != 0) {
        KLOG_ERROR("[dwmmc] CMD0 failed\n");
        return -1;
    }
    timer_delay_ms(2);

    /* CMD8: SEND_IF_COND，确认 SD 2.0+ 和 3.3V */
    if (dwmmc_send_cmd(8, 0x1AA, SDMMC_CMD_R1, resp) == 0) {
        KLOG_INFO("[dwmmc] CMD8 resp=0x%08x\n", resp[0]);
        if ((resp[0] & 0xFFFU) != 0x1AAU) {
            KLOG_ERROR("[dwmmc] CMD8 echo mismatch: 0x%08x\n", resp[0]);
            return -1;
        }
    } else {
        KLOG_WARN("[dwmmc] CMD8 failed (SD 1.x card?)\n");
    }

    /* ACMD41: SD_SEND_OP_COND，轮询 OCR busy 位 */
    for (int i = 0; i < DWMMC_MAX_RETRY; i++) {
        if (dwmmc_send_cmd(55, 0, SDMMC_CMD_R1, NULL) != 0) {
            if (i < 3)
                KLOG_WARN("[dwmmc] CMD55 retry %d failed\n", i);
            timer_delay_ms(1);
            continue;
        }
        if (dwmmc_send_cmd(41, 0x40FF8000U, SDMMC_CMD_R3, resp) == 0) {
            ocr = resp[0];
            if (ocr & (1U << 31)) {
                sdhc = (ocr & (1U << 30)) != 0;
                break;
            }
        }
        timer_delay_ms(10);
    }

    if (!(ocr & (1U << 31))) {
        KLOG_ERROR("[dwmmc] ACMD41 timeout (OCR=0x%08x)\n", ocr);
        return -1;
    }

    /* CMD2: ALL_SEND_CID (R2) */
    if (dwmmc_send_cmd(2, 0, SDMMC_CMD_R2, resp) != 0) {
        KLOG_ERROR("[dwmmc] CMD2 failed\n");
        return -1;
    }

    /* CMD3: SEND_RELATIVE_ADDR (R6)，取 RCA */
    if (dwmmc_send_cmd(3, 0, SDMMC_CMD_R1, resp) != 0) {
        KLOG_ERROR("[dwmmc] CMD3 failed\n");
        return -1;
    }
    g_dwmmc.rca = resp[0] & 0xFFFF0000U;

    /* CMD9: SEND_CSD (R2) */
    if (dwmmc_send_cmd(9, g_dwmmc.rca, SDMMC_CMD_R2, resp) != 0) {
        KLOG_ERROR("[dwmmc] CMD9 failed\n");
        return -1;
    }
    if (dwmmc_parse_csd(resp) != 0)
        return -1;

    /* CMD7: SELECT_CARD (R1b) */
    if (dwmmc_send_cmd(7, g_dwmmc.rca, SDMMC_CMD_R1B, resp) != 0) {
        KLOG_ERROR("[dwmmc] CMD7 failed\n");
        return -1;
    }
    dwmmc_wait_not_busy(1000);

    /* ACMD6: SET_BUS_WIDTH = 4 bit */
    if (dwmmc_send_cmd(55, g_dwmmc.rca, SDMMC_CMD_R1, NULL) != 0 ||
        dwmmc_send_cmd(6, 2, SDMMC_CMD_R1, NULL) != 0) {
        KLOG_ERROR("[dwmmc] ACMD6 (4-bit) failed\n");
        return -1;
    }

    /* CMD16: SET_BLOCKLEN=512（SDHC 固定 512，失败不致命） */
    dwmmc_send_cmd(16, DWMMC_BLOCK_SIZE, SDMMC_CMD_R1, NULL);

    /* 切 4-bit；先尝试 CMD6 高速模式，失败则回退 25 MHz。 */
    dwmmc_wr(DWMMC_CTYPE, CTYPE_4BIT);
    if (dwmmc_switch_high_speed() != 0) {
        if (dwmmc_set_clock(DWMMC_WORK_HZ) != 0) {
            KLOG_ERROR("[dwmmc] failed to set 25 MHz\n");
            return -1;
        }
    }

    g_dwmmc.initialized = true;

    KLOG_INFO("[dwmmc] SD card: %llu MiB, CSD v%u.0, RCA=0x%08x, 4-bit @ %u Hz\n",
              (unsigned long long)(g_dwmmc.capacity >> 20), (unsigned)(g_dwmmc.csd_structure + 1), g_dwmmc.rca,
              (unsigned)(dwmmc_rd(DWMMC_CLKDIV) == 0 ? DWMMC_HS_HZ : DWMMC_WORK_HZ));
    if (!sdhc && g_dwmmc.csd_structure == 0)
        KLOG_DEBUG("[dwmmc] SDSC card: CMD arguments are byte addresses\n");

    return 0;
}

int dwmmc_init(void)
{
    memset(&g_dwmmc, 0, sizeof(g_dwmmc));

    g_dwmmc.base = platform_get_mmio("sdmmc", "sd_base");
    if (!g_dwmmc.base) {
        KLOG_ERROR("[dwmmc] platform.sdmmc.sd_base not configured\n");
        return -1;
    }

    g_dwmmc.bus_hz = platform_get_uint("sdmmc", "bus_hz");
    if (!g_dwmmc.bus_hz)
        g_dwmmc.bus_hz = DWMMC_DEFAULT_BUS_HZ;

    /* 卡检测：CDETECT bit0 = 0 表示插着卡 */
    if (dwmmc_rd(DWMMC_CDETECT) & 1U) {
        KLOG_WARN("[dwmmc] no SD card detected\n");
        return -1;
    }

    if (dwmmc_reset_controller() != 0)
        return -1;

    if (dwmmc_card_init() != 0)
        return -1;

    return 0;
}

int dwmmc_read_blocks(uint32_t lba, void *buf, size_t count)
{
    int rc;
    spin_lock(&g_dwmmc_lock);
    rc = dwmmc_transfer(lba, buf, count, true);
    spin_unlock(&g_dwmmc_lock);
    return rc;
}

int dwmmc_write_blocks(uint32_t lba, const void *buf, size_t count)
{
    int rc;
    spin_lock(&g_dwmmc_lock);
    rc = dwmmc_transfer(lba, (void *)buf, count, false);
    spin_unlock(&g_dwmmc_lock);
    return rc;
}

uint64_t dwmmc_capacity_bytes(void)
{
    return g_dwmmc.initialized ? g_dwmmc.capacity : 0;
}

uint64_t dwmmc_capacity_blocks(void)
{
    return g_dwmmc.initialized ? g_dwmmc.capacity / DWMMC_BLOCK_SIZE : 0;
}

/* ── lwext4 块设备接口 ─────────────────────────────────────────────── */
#include <ext4_blockdev.h>
#include <ext4_errno.h>

static int dwmmc_bdev_open(struct ext4_blockdev *bdev)
{
    if (!g_dwmmc.initialized) {
        if (dwmmc_init() != 0)
            return EIO;
    }
    bdev->bdif->ph_bcnt = dwmmc_capacity_blocks();
    if (!bdev->part_size || bdev->part_size > g_dwmmc.capacity)
        bdev->part_size = g_dwmmc.capacity;
    return EOK;
}

static int dwmmc_bdev_bread(struct ext4_blockdev *bdev, void *buf, uint64_t blk_id, uint32_t blk_cnt)
{
    (void)bdev;
    return dwmmc_read_blocks((uint32_t)blk_id, buf, blk_cnt) == 0 ? EOK : EIO;
}

static int dwmmc_bdev_bwrite(struct ext4_blockdev *bdev, const void *buf, uint64_t blk_id, uint32_t blk_cnt)
{
    (void)bdev;
    return dwmmc_write_blocks((uint32_t)blk_id, buf, blk_cnt) == 0 ? EOK : EIO;
}

static int dwmmc_bdev_close(struct ext4_blockdev *bdev)
{
    (void)bdev;
    return EOK;
}

EXT4_BLOCKDEV_STATIC_INSTANCE(g_dwmmc_bdev, DWMMC_BLOCK_SIZE, 0, dwmmc_bdev_open, dwmmc_bdev_bread, dwmmc_bdev_bwrite,
                              dwmmc_bdev_close, NULL, NULL);

struct ext4_blockdev *dwmmc_get_bdev(void)
{
    return &g_dwmmc_bdev;
}

static int dwmmc_probe(const device_t *dev)
{
    (void)dev;

    if (dwmmc_init() != 0) {
#if DWMMC_ROOT
        return -1;
#else
        return 0; /* Bring-up 自检失败不应让整个内核 panic */
#endif
    }

    /* Bring-up 自检：读 LBA0，日志里看到 0xAA55 就说明读路径通了。
       这块卡现在是 GPT（保护性 MBR，type=0xEE）。 */
    uint8_t sec[DWMMC_BLOCK_SIZE];
    if (dwmmc_read_blocks(0, sec, 1) == 0) {
        uint16_t sig = (uint16_t)sec[510] | ((uint16_t)sec[511] << 8);
        KLOG_INFO("[dwmmc] LBA0: sig=0x%04x p1_type=0x%02x\n", sig, sec[446 + 4]);
    } else {
        KLOG_ERROR("[dwmmc] LBA0 read failed\n");
    }

#ifdef DWMMC_TEST_WRITE
    {
        static uint8_t wbuf[8 * DWMMC_BLOCK_SIZE];
        static uint8_t rbuf[8 * DWMMC_BLOCK_SIZE];

        for (uint32_t i = 0; i < sizeof(wbuf); i++)
            wbuf[i] = (uint8_t)(i * 7U + 3U);
        memset(rbuf, 0, sizeof(rbuf));

        int wrc = dwmmc_write_blocks(DWMMC_TEST_WRITE_LBA, wbuf, 8);
        int rrc = (wrc == 0) ? dwmmc_read_blocks(DWMMC_TEST_WRITE_LBA, rbuf, 8) : -1;
        bool ok = (wrc == 0 && rrc == 0 && memcmp(wbuf, rbuf, sizeof(wbuf)) == 0);
        KLOG_INFO("[dwmmc] write/read test LBA %u..%u: %s (w=%d r=%d)\n", DWMMC_TEST_WRITE_LBA,
                  DWMMC_TEST_WRITE_LBA + 7, ok ? "PASS" : "FAIL", wrc, rrc);
    }
#endif

#if DWMMC_ROOT
    return block_register_root_mbr(dwmmc_get_bdev());
#else
    KLOG_INFO("[dwmmc] probe-only mode (DWMMC_ROOT=0), root device untouched\n");
    return 0;
#endif
}

DRIVER_ENTRY(driver_dwmmc) = {
    .name = "dwmmc",
    .cls = DRV_STORAGE,
    .phase = DRV_PHASE_STORAGE,
    .start_phase = DRV_PHASE_COUNT,
    .probe = dwmmc_probe,
};
