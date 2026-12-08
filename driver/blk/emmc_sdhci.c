/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   driver/blk/emmc_sdhci.c — RK3588 eMMC（DWC MSHC / SDHCI）数据盘

   eMMC 控制器 mmc@fe2e0000 是 rockchip,rk3588-dwcmshc（SDHCI），不是 SD 的
   DW MMC。U-Boot 已把卡初始化成 HS200 200 MHz 8-bit；本驱动不重新识别卡，
   只 CMD7 重新选中、解析 GPT 找到 Linux 数据分区，注册成第二个 ext4 块设备
   （/data，读写挂载）。

   写通路的关键：SDHCI_RESET_ALL 只复位控制器，不会恢复 DWC MSHC 的 HS200
   DLL/调相；在 200 MHz 下读还能跑，但写方向的 CRC status 采样不到，CMD24/25
   表现为数据阶段不启动、或卡停在 PROG 后永不返回。probe 在 CMD7 之后用
   CMD6 把卡切到 high-speed（HS_TIMING=1），控制器同步切 50 MHz/SDR25 并
   关闭 HS200 DLL，之后 SDMA + XFER_CMPL 读写都正常。

   数据面 SDMA（32-bit）：
     - HOST_CTL1 DMA Select = 0（SDMA）；SDMA 系统地址写 0x00。
     - 单块 CMD17/CMD24，多块 CMD18/CMD25 + Auto CMD12，每次 8 块（4 KiB）。
     - 完成只认 XFER_CMPL(bit1)；DMA_END(bit3) 只是描述符 DMA 完成。
     - 写完成后 CMD13 等到 CURRENT_STATE=TRAN，避免下一读撞上卡内部编程。

   参考 Linux drivers/mmc/host/sdhci.c、sdhci-of-dwcmshc.c 的 dwcmshc_rk_set_clock
   与 sdhci_set_clock。
*/

#include "types.h"
#include "mmio.h"
#include "klog.h"
#include "string.h"
#include "cache.h"
#include "spinlock.h"
#include "driver/driver.h"
#include "driver/block.h"
#include "driver/time.h"
#include "platform/platform_cfg.h"
#include "mm/mm_vm.h"
#include "fs/fs_init.h"

#define R_ARG2          0x00U /* ARGUMENT2 / auto CMD23 块数 */
#define R_BLK_SIZE_CNT  0x04U
#define R_ARG1          0x08U
#define R_XFER_MODE_CMD 0x0CU
#define R_CMD           0x0EU
#define R_RESP0         0x10U
#define R_BUFFER        0x20U
#define R_PSTATE        0x24U
#define R_HOST_CTL1     0x28U
#define R_PWR_CTL       0x29U
#define R_CLK_CTL       0x2CU
#define R_TIMEOUT_CTL   0x2EU
#define R_INT_STS       0x30U
#define R_INT_STS_EN    0x34U
#define R_INT_SIG_EN    0x38U
#define R_CAP1          0x40U
#define R_CAP2          0x44U
#define R_ADMA_ERR      0x54U
#define R_HOST_CTL2     0x3EU
#define R_ADMA_ADDR     0x58U
#define R_ADMA_ADDR_HI  0x5CU
#define R_SW_RESET      0x2FU

#define SDHCI_RESET_ALL  0x01U
#define SDHCI_RESET_CMD  0x02U
#define SDHCI_RESET_DATA 0x04U

#define PSTATE_CMD_INHIBIT   (1U << 0)
#define PSTATE_DAT_INHIBIT   (1U << 1)
#define PSTATE_DAT_LINE_ACTIVE (1U << 2)
#define PSTATE_BUFFER_WRITE_ENABLE (1U << 10) /* SDHCI_SPACE_AVAILABLE */
#define PSTATE_BUFFER_READ_ENABLE  (1U << 6)  /* DWC MSHC: SDHCI 2.0 布局 */
#define PSTATE_CARD_INSERTED (1U << 16)

#define HCTL2_CMD23_EN  (1U << 11) /* SDHCI_CMD23_ENABLE */
#define HCTL_DMA_MASK   (0x3U << 3)
#define HCTL_DMA_ADMA32 (0x1U << 4)
#define HCTL_DAT_8BIT   (1U << 5)
#define HCTL_HS_EN      (1U << 2)
#define HCTL_SD_BUS_PWR (1U << 8)

#define CLK_TOUT_MASK (0xFU << 16)
#define CLK_TOUT_MAX  (14U << 16)

#define INT_CMD_CMPL  (1U << 0)
#define INT_XFER_CMPL (1U << 1)
#define INT_DMA_END   (1U << 3)
#define INT_ERR       (1U << 15)
#define INT_CLEAR_ALL 0xFFFFFFFFU

#define XFER_DMA_EN      (1U << 0)
#define XFER_BLK_CNT_EN  (1U << 1)
#define XFER_AUTOCMD12   (1U << 2)
#define XFER_DIR_READ    (1U << 4)
#define XFER_MULTI_BLK   (1U << 5)
#define XFER_AUTOCMD23    (1U << 3) /* SDHCI_TRNS_AUTO_CMD23 */
#define CMD_RESP_48      (2U << 16)
#define CMD_RESP_48BUSY  (3U << 16)
#define CMD_RESP_136     (1U << 16)
#define CMD_CRC_EN       (1U << 19)
#define CMD_IDX_EN       (1U << 20)
#define CMD_DATA_PRESENT (1U << 21)
#define CMD_IDX(n)       (((uint32_t)(n) & 0x3FU) << 24)

#define CMDW_R1(n)  (CMD_IDX(n) | CMD_RESP_48 | CMD_CRC_EN | CMD_IDX_EN)
#define CMDW_R1B(n) (CMD_IDX(n) | CMD_RESP_48BUSY | CMD_CRC_EN | CMD_IDX_EN)

#define EMMC_BLOCK_SIZE 512U
#define EMMC_BLOCK_SIZE_REG 0x7200U /* SDHCI_MAKE_BLKSZ(7, 512) */
#define SZ_128M             0x08000000UL
#define ADMA2_TRAN_VALID    0x21U
#define ADMA2_NOP_END_VALID 0x03U
#define ADMA2_END           0x02U
#define ADMA2_INT           0x04U
#define INT_DATA_TIMEOUT    (1U << 20)
#define INT_DATA_CRC        (1U << 21)
#define INT_DATA_END_BIT    (1U << 22)
#define INT_ADMA_ERROR      (1U << 25)
#define INT_AUTO_CMD_ERR    (1U << 24)
#define R_AUTO_CMD_STATUS   0x3CU
#define INT_DATA_ERR_MASK   (INT_ERR | INT_DATA_TIMEOUT | INT_DATA_CRC | INT_DATA_END_BIT | INT_ADMA_ERROR | INT_AUTO_CMD_ERR)
#define EMMC_BASE_PA    0xFE2E0000UL
#define EMMC_WP_PROBE 0
#define EMMC_KEEP_UBOOT 0
#define EMMC_INHERIT 1
#define EMMC_SKIP_RESET 0
#define EMMC_WRITE_ONLY_TEST 0
#define EMMC_INHERIT_SELECTED 1
#define EMMC_RAW_TEST 0
#define EMMC_BLK_PAGES  64U /* 32 KiB/CMD18/25；失败自动回退单块 */

static uintptr_t g_base;
static bool g_ready;
static uint32_t g_capacity_blocks;
static uint32_t g_rca;
static uint32_t g_sdma_cur;
static spinlock_t g_emmc_lock = SPINLOCK_INIT;

static inline uint32_t emmc_rd(uint32_t off)
{
    return read32((const volatile void *)(g_base + off));
}

static inline void emmc_wr(uint32_t off, uint32_t v)
{
    write32(v, (volatile void *)(g_base + off));
}

static inline uint8_t emmc_rd8(uint32_t off)
{
    return read8((const volatile void *)(g_base + off));
}

static inline void emmc_wr8(uint32_t off, uint8_t v)
{
    write8(v, (volatile void *)(g_base + off));
}

static inline uint16_t emmc_rd16(uint32_t off)
{
    return read16((const volatile void *)(g_base + off));
}

static inline void emmc_wr16(uint32_t off, uint16_t v)
{
    write16(v, (volatile void *)(g_base + off));
}

static int emmc_wait_idle(uint32_t timeout_ms)
{
    uint64_t deadline = timer_get_uptime_ms() + timeout_ms;

    while (emmc_rd(R_PSTATE) & (PSTATE_CMD_INHIBIT | PSTATE_DAT_INHIBIT | PSTATE_DAT_LINE_ACTIVE)) {
        if (timer_get_uptime_ms() >= deadline)
            return -1;
        timer_delay_us(50);
    }
    return 0;
}

static int emmc_wait_cmd(void)
{
    uint64_t deadline = timer_get_uptime_ms() + 100;

    for (;;) {
        uint32_t sts = emmc_rd(R_INT_STS);
        if (sts & (INT_ERR | INT_AUTO_CMD_ERR)) {
            KLOG_WARN_SAMPLE("[emmc] cmd error int=0x%08x auto=0x%04x\n", sts, emmc_rd16(R_AUTO_CMD_STATUS));
            emmc_wr(R_INT_STS, INT_CLEAR_ALL);
            return -1;
        }
        if (sts & INT_CMD_CMPL) {
            emmc_wr(R_INT_STS, INT_CMD_CMPL);
            return 0;
        }
        if (timer_get_uptime_ms() >= deadline) {
            KLOG_WARN_SAMPLE("[emmc] cmd timeout\n");
            emmc_wr(R_INT_STS, INT_CLEAR_ALL);
            return -1;
        }
        timer_delay_us(50);
    }
}

/*
   SDHCI 3.0 的时钟分频是 10 位：低 8 位在 CLK_CTL[15:8]，高 2 位在
   CLK_CTL[7:6]。之前把 7 写进 [7:0] 当“分频 7”，其实 [7:0] 是
   INT_EN/STABLE/CARD_EN，分频为 0 => SDCLK = 基频 200 MHz。这解释了
   为什么读能跑、写不行：写方向的 CRC status 在 200 MHz 下没有 DLL/调相
   就采样不到。识别阶段必须先降到 400 kHz。
*/
#define DWCMSHC_HOST_CTRL3      0x508U
#define DWCMSHC_EMMC_DLL_CTRL   0x800U
#define DWCMSHC_EMMC_DLL_RXCLK  0x804U
#define DWCMSHC_EMMC_DLL_TXCLK  0x808U
#define DWCMSHC_EMMC_DLL_STRBIN 0x80CU
#define DWCMSHC_EMMC_DLL_CMDOUT 0x810U
#define DWCMSHC_EMMC_ATCTRL     0x540U
#define DWCMSHC_EMMC_CONTROL    0x52CU
#define DWCMSHC_EMMC_MISC_CON   0x81CU

/* Linux dwcmshc_rk_set_clock：clock <= 52 MHz 时必须关掉 U-Boot 留下的
   HS200 DLL，否则 400 kHz 识别阶段的响应采样会被 DLL 弄坏（CMD1 OCR
   只剩一个电压位、永远 busy）。 */
/* 按 tgoskits drivers/ax-driver/.../sdhci_rk3588 的 low-speed vendor
   配置（对应 Linux dwcmshc_rk_set_clock <=52MHz 分支）：
   - HOST_CTRL3: 关 cmd conflict，保持内部时钟不 gate
   - DLL_CTRL: BYPASS | START（不是简单写 0）
   - DLL_RXCLK: ORI_GATE (bit31)
   - DLL_STRBIN: DLYENA | NUM_SEL | 0x16<<16
   - MISC_CON: 打开 INTCLK_EN
   - EMMC_CONTROL: CARD_IS_EMMC
   之前的实现把 DLL 全清 0，50 MHz 读会出现 DATA_END_BIT。 */
static void emmc_configure_hs_vendor(void)
{
    /* 这是 boot_wp.log 里实测能写 LBA34/2050 的旧配置（Linux
       dwcmshc_rk_set_clock <=52MHz 分支）。tgoskits 的 BYPASS|START /
       ORI_GATE 版本反而让 50 MHz 写不启动，先回到旧值。 */
    emmc_wr(DWCMSHC_EMMC_DLL_CTRL, 0);
    emmc_wr(DWCMSHC_EMMC_DLL_RXCLK, 0);
    emmc_wr(DWCMSHC_EMMC_DLL_TXCLK, 0);
    emmc_wr(DWCMSHC_EMMC_DLL_CMDOUT, 0);
    emmc_wr(DWCMSHC_EMMC_DLL_STRBIN, (1U << 27) | (1U << 26) | (0x10U << 16));
    emmc_wr(DWCMSHC_EMMC_ATCTRL, 0);
    emmc_wr(DWCMSHC_HOST_CTRL3, emmc_rd(DWCMSHC_HOST_CTRL3) & ~1U);
    timer_delay_us(100);
}

static int emmc_set_clock_div(uint32_t div)
{
    uint32_t clk = emmc_rd(R_CLK_CTL);

    emmc_wr(R_CLK_CTL, clk & ~0x4U); /* 先关 SD clock */
    timer_delay_us(10);

    clk &= ~(0xFF00U | 0x00C0U | 0x7U);
    clk |= ((div & 0xFFU) << 8) | (((div >> 8) & 0x3U) << 6) | 0x1U;
    emmc_wr(R_CLK_CTL, clk);

    for (int i = 0; i < 1000; i++) {
        if (emmc_rd(R_CLK_CTL) & 0x2U)
            break;
        timer_delay_us(100);
    }
    clk = emmc_rd(R_CLK_CTL);
    if (!(clk & 0x2U)) {
        KLOG_WARN("[emmc] clock divider %u never stable (clk=0x%08x)\n", div, clk);
        return -1;
    }
    emmc_wr(R_CLK_CTL, clk | 0x4U); /* 开 SD clock */
    timer_delay_us(100);
    if (div >= 2) /* <= 50 MHz：关闭 HS200 DLL */
        emmc_configure_hs_vendor();
    return 0;
}

static int emmc_send_cmd(uint32_t cmdw, uint32_t arg)
{
    if (emmc_wait_idle(100) != 0)
        return -1;
    emmc_wr(R_INT_STS, INT_CLEAR_ALL);
    /* U-Boot sdhci_send_command 的顺序：Transfer Mode -> ARGUMENT -> COMMAND。
       DWC MSHC 写方向在 ARGUMENT 之后才会启动数据阶段；之前先写 ARG1
       再写 mode，CMD24 的 R1 正常但数据阶段不启动。 */
    emmc_wr16(R_XFER_MODE_CMD, (uint16_t)(cmdw & 0xFFFFU));
    emmc_wr(R_ARG1, arg);
    emmc_wr16(R_CMD, (uint16_t)(cmdw >> 16));
    return emmc_wait_cmd();
}

/*
   数据结束只认 XFER_CMPL。DMA_END 只表示 ADMA 描述符处理完；写方向以
   DMA_END 提前返回会让 DAT 线保持 inhibit。100 ms 足够 eMMC 512B/32KB
   的 CRC + 编程收尾。
*/
/*
   读：等 XFER_CMPL。
   写：DWC MSHC 不置 XFER_CMPL，DMA_END 后再等 PSTATE 的 CMD/DAT inhibit
       清零（卡侧真正释放 DAT0）即算完成。之前的 SDHCI 文档写法在这里不适用。
*/
/*
   写后等卡真正 READY_FOR_DATA。CMD13 的 RCA 在 arg[31:16]；传裸 RCA 等于
   问地址 0，卡不会应答（之前那次“ready”其实没问到）。写方向 SDMA/ADMA 的
   完成只代表主机侧，卡内部编程结束前发下一条读会撞 DAT busy。
*/
static int emmc_wait_ready(uint32_t timeout_ms)
{
    uint64_t deadline = timer_get_uptime_ms() + timeout_ms;

    for (;;) {
        if (emmc_send_cmd(CMDW_R1(13), g_rca << 16) == 0) {
            uint32_t r1 = emmc_rd(R_RESP0);
            /* bits19..31 是 ERROR/CC/ECC/CRC/WP/ADDR 等错误位 */
            if (r1 & 0xFFF80000U) {
                KLOG_WARN_SAMPLE("[emmc] CMD13 write error r1=0x%08x\n", r1);
                return -1;
            }
            /*
               必须等 CURRENT_STATE 回到 TRAN(4)。只检查 READY_FOR_DATA
               会在卡仍处于 PROG(6) 时提前返回，下一读撞上卡内部编程。
            */
            uint32_t state = (r1 >> 9) & 0xFU;
            if (state == 4 && (r1 & (1U << 8)))
                return 0;
        }
        if (timer_get_uptime_ms() >= deadline) {
            KLOG_WARN_SAMPLE("[emmc] card not ready after write\n");
            return -1;
        }
        timer_delay_us(100);
    }
}

/*
   U-Boot 把 eMMC 留在 HS200 200 MHz（1.8V + DLL 调相）。SDHCI_RESET_ALL
   只复位控制器，DLL/调相不会恢复；在这个状态下读还能跑，但写方向的
   CRC status 采样不到，CMD24/25 会停在“数据阶段不启动”或卡在 PROG。
   Linux 在 <=52 MHz 时显式关掉 HS200 DLL 并把卡切回 high-speed，这里
   做同样的事：CMD6 切 HS_TIMING=1，控制器切 50 MHz/SDR25。
*/
static int emmc_switch_to_hs(void)
{
    uint32_t r1;
    int rc;

    if (emmc_wait_idle(100) != 0)
        return -1;

    rc = emmc_send_cmd(CMDW_R1B(6), (1U << 24) | (1U << 16) | (185U << 8));
    r1 = emmc_rd(R_RESP0);
    if (rc != 0 || (r1 & (1U << 7))) {
        KLOG_WARN("[emmc] CMD6 HS_TIMING failed rc=%d r1=0x%08x\n", rc, r1);
        return -1;
    }
    timer_delay_ms(10);

    emmc_wr16(R_HOST_CTL2, 0x0001); /* MMC_HS SDR25（不置 VDD_180） */
    emmc_wr(R_HOST_CTL1, emmc_rd(R_HOST_CTL1) | HCTL_DAT_8BIT | HCTL_HS_EN);
    if (emmc_set_clock_div(2) != 0) /* 200 MHz / 4 = 50 MHz，并关 HS200 DLL */
        return -1;
    timer_delay_ms(5);

    if (emmc_wait_ready(200) != 0) {
        KLOG_WARN("[emmc] card not ready after HS switch\n");
        return -1;
    }
    KLOG_INFO("[emmc] high-speed mode: 50 MHz, 8-bit, SDR25\n");
    return 0;
}

/*
   数据完成只认 XFER_CMPL(bit1)；DMA_END(bit3) 只是描述符 DMA 完成。
   卡切回 high-speed（50 MHz）后 DWC MSHC 会正常产生 XFER_CMPL；之前
   200 MHz HS200 下写方向不产生，是 DLL/调相缺失导致的。
*/
static int emmc_wait_xfer(void)
{
    uint64_t deadline = timer_get_uptime_ms() + 500;

    for (;;) {
        uint32_t sts = emmc_rd(R_INT_STS);
        if (sts & INT_DATA_ERR_MASK) {
            KLOG_WARN_SAMPLE("[emmc] xfer error int=0x%08x adma=0x%02x state=0x%08x auto=0x%04x\n", sts,
                             emmc_rd(R_ADMA_ERR) & 0xFFU, emmc_rd(R_PSTATE), emmc_rd16(R_AUTO_CMD_STATUS));
            emmc_wr(R_INT_STS, 0xFFFFFFFFU);
            return -1;
        }
        if (sts & INT_DMA_END) {
            /* SDMA 128 KiB 边界：U-Boot sdhci_transfer_data 在这里把
               SDMA 地址推到下一个边界再继续，否则传输停在 DMA_END，
               XFER_CMPL 永远不来（读表现为 DATA_AVAIL/超时，写表现为
               数据阶段“不启动”，卡停在 RCV）。 */
            g_sdma_cur = (g_sdma_cur & ~(0x20000U - 1U)) + 0x20000U;
            emmc_wr(R_INT_STS, INT_DMA_END);
            emmc_wr(R_ARG2, g_sdma_cur);
            continue;
        }
        if (sts & INT_XFER_CMPL) {
            emmc_wr(R_INT_STS, INT_XFER_CMPL | INT_DMA_END);
            return 0;
        }
        if (timer_get_uptime_ms() >= deadline) {
            KLOG_WARN_SAMPLE("[emmc] xfer timeout int=0x%08x adma=0x%02x state=0x%08x\n",
                             emmc_rd(R_INT_STS), emmc_rd(R_ADMA_ERR) & 0xFFU, emmc_rd(R_PSTATE));
            emmc_wr(R_INT_STS, 0xFFFFFFFFU);
            return -1;
        }
        timer_delay_us(50);
    }
}

/*
   数据面超时后复位 CMD/DATA 状态机再重试一次。DWC MSHC 的 ADMA 在
   int=0 / adma=0x60 / PSTATE DAT line active 时会卡住，必须软复位
   DATA 通路，否则后续所有读写都会一直超时。
*/
static void emmc_reset_xfer(void)
{
    emmc_wr8(R_SW_RESET, SDHCI_RESET_CMD | SDHCI_RESET_DATA);
    for (int i = 0; i < 1000; i++) {
        if (!(emmc_rd8(R_SW_RESET) & (SDHCI_RESET_CMD | SDHCI_RESET_DATA)))
            break;
        timer_delay_us(100);
    }
    emmc_wr(R_INT_STS, 0xFFFFFFFFU);
}

/* SDMA：不经过 ADMA 描述符表，直接把数据缓冲物理地址写到 SDMA 系统地址(0x00)。
   ADMA 在写操作后会被卡在 change-address(adma=0x60)，SDMA 绕开它。 */
/* cache.h 的 range 循环从非对齐 addr 起步、按 line 步进，会漏掉最后一个
   不完整 cache line（512 KiB 大文件最后 24 B 写坏/读旧就是这么来的）。
   这里把范围向下/向上取整到 cache line。 */
static void emmc_dma_clean(const void *buf, size_t bytes)
{
    uintptr_t cl = get_cache_line_size();
    uintptr_t a = (uintptr_t)buf & ~(cl - 1U);
    uintptr_t e = ((uintptr_t)buf + bytes + cl - 1U) & ~(cl - 1U);
    clean_and_invalidate_dcache_range((void *)a, e - a);
}

static void emmc_dma_inval(const void *buf, size_t bytes)
{
    uintptr_t cl = get_cache_line_size();
    uintptr_t a = (uintptr_t)buf & ~(cl - 1U);
    uintptr_t e = ((uintptr_t)buf + bytes + cl - 1U) & ~(cl - 1U);
    invalidate_dcache_range((void *)a, e - a);
}

static int emmc_sdma_prepare(const void *buf, size_t bytes)
{
    uint64_t pa64 = virt_to_phys(buf);
    if (!buf || bytes == 0 || bytes > 0xFFFFU || (pa64 >> 32) != 0)
        return -1;
    emmc_dma_clean(buf, bytes);
    emmc_wr(R_HOST_CTL1, emmc_rd(R_HOST_CTL1) & ~HCTL_DMA_MASK); /* DMA_SELECT=SDMA */
    g_sdma_cur = (uint32_t)pa64;
    emmc_wr(R_ARG2, g_sdma_cur);
    return 0;
}

/* ADMA2 单块描述符表。tgoskits 的 production 路径是 ADMA2-only，SDMA 在
   DWC MSHC 上不可靠。 */
static uint8_t g_adma_desc[64] __attribute__((aligned(64)));

/*
   下面这些是排障期留下的“备用/诊断”helper：实测在本板卡上没有走通，
   生产路径仍是 SDMA/PIO（见 emmc_write_chunk_once）。其中
   emmc_write_chunk_adma() 只在 #if EMMC_WP_PROBE 的诊断块里被调用；
   其余（CRU reset、写保护组清理、CMD25 多块写）当前没有任何调用点。

   它们记录了硬件行为（CRU reset 的位、写保护组大小、CMD24/CMD25 的差异），
   删掉会丢信息，所以保留并标 UNUSED —— 标了以后仍参与编译，不会腐烂。
   真要启用某条路径时，去掉对应的 UNUSED 并接上调用点。
*/
static UNUSED int emmc_adma_prepare(const void *buf, size_t bytes)
{
    struct adma2_desc {
        uint16_t attr;
        uint16_t len;
        uint32_t addr;
    } __attribute__((packed));
    struct adma2_desc *d = (struct adma2_desc *)g_adma_desc;
    uint64_t pa = virt_to_phys(buf);
    uint64_t tpa = virt_to_phys(g_adma_desc);

    if (!buf || bytes == 0 || bytes > 0xFFFFU || (pa >> 32) != 0 || (tpa >> 32) != 0)
        return -1;
    d[0].attr = 0x21; /* TRAN | VALID */
    d[0].len = (uint16_t)bytes;
    d[0].addr = (uint32_t)pa;
    d[1].attr = 0x03; /* NOP | END | VALID */
    d[1].len = 0;
    d[1].addr = 0;
    clean_and_invalidate_dcache_range(g_adma_desc, sizeof(g_adma_desc));
    emmc_dma_clean(buf, bytes);

    emmc_wr(R_HOST_CTL1, (emmc_rd(R_HOST_CTL1) & ~HCTL_DMA_MASK) | HCTL_DMA_ADMA32);
    emmc_wr(R_ADMA_ADDR, (uint32_t)tpa);
    emmc_wr(R_ADMA_ADDR_HI, 0);
    return 0;
}

/* 多块 CMD18/25 结束后卡仍在 data state，按 tgoskits 的做法发手动
   CMD12（不用 Auto CMD12），再等卡回 TRAN。 */
static int emmc_stop_transfer(void)
{
    int rc = emmc_send_cmd(CMDW_R1B(12), 0);
    uint16_t auto_st = emmc_rd16(R_AUTO_CMD_STATUS);
    if (rc != 0 || (auto_st & 0x00E0U))
        KLOG_WARN_SAMPLE("[emmc] CMD12 rc=%d auto=0x%04x\n", rc, auto_st);
    return rc;
}

static int emmc_read_chunk_once(uint32_t lba, void *buf, size_t count)
{
    if (!g_ready || !buf || count == 0 || count > EMMC_BLK_PAGES)
        return -1;

    size_t bytes = count * EMMC_BLOCK_SIZE;
    int rc;

    if (emmc_sdma_prepare(buf, bytes) != 0)
        return -1;

    emmc_wr16(R_BLK_SIZE_CNT, (uint16_t)EMMC_BLOCK_SIZE_REG);
    emmc_wr16(R_BLK_SIZE_CNT + 2, (uint16_t)count);
    uint32_t cmd = CMDW_R1(count == 1 ? 17 : 18) | CMD_DATA_PRESENT | XFER_DIR_READ | XFER_BLK_CNT_EN |
                   XFER_DMA_EN;
    if (count > 1)
        cmd |= XFER_MULTI_BLK;
    rc = emmc_send_cmd(cmd, lba);
    if (rc != 0)
        return rc;

    rc = emmc_wait_xfer();
    if (rc == 0) {
        emmc_dma_inval(buf, bytes);
        if (count > 1)
            rc = emmc_stop_transfer();
        /* 读完之后卡可能还在 data state；等回 TRAN 再发下一条命令，
           否则下一次读会看到 PSTATE DAT active。 */
        if (rc == 0)
            rc = emmc_wait_ready(500);
    } else {
        KLOG_WARN("[emmc] read lba=%u count=%zu failed int=0x%08x adma=0x%02x pstate=0x%08x\n", lba, count,
                  emmc_rd(R_INT_STS), emmc_rd(R_ADMA_ERR) & 0xFFU, emmc_rd(R_PSTATE));
    }
    return rc;
}

/* PIO 读兜底：先等 XFER_CMPL（整块数据进 FIFO），再从 Buffer Data Port 排空。 */
static int emmc_read_chunk_pio(uint32_t lba, void *buf, size_t count)
{
    size_t bytes = count * EMMC_BLOCK_SIZE;
    int rc;

    if (count != 1)
        return -1;

    emmc_wr16(R_BLK_SIZE_CNT, (uint16_t)EMMC_BLOCK_SIZE_REG);
    emmc_wr16(R_BLK_SIZE_CNT + 2, (uint16_t)count);
    uint32_t cmd = CMDW_R1(count == 1 ? 17 : 18) | CMD_DATA_PRESENT | XFER_DIR_READ | XFER_BLK_CNT_EN;
    if (count > 1)
        cmd |= XFER_MULTI_BLK;
    rc = emmc_send_cmd(cmd, lba);
    if (rc != 0)
        return rc;

    rc = emmc_wait_xfer();
    if (rc != 0)
        return rc;

    uint32_t *p = (uint32_t *)buf;
    for (size_t i = 0; i < bytes; i += sizeof(uint32_t))
        *p++ = emmc_rd(R_BUFFER);
    return 0;
}

static int emmc_read_chunk(uint32_t lba, void *buf, size_t count)
{
    int rc = emmc_read_chunk_once(lba, buf, count);
    if (rc == 0)
        return 0;

    if (count > 1) {
        /* 多块失败：CMD12 + reset，然后按单块重试，保证 /data 不会因为
           某张卡多块不稳而整块读失败。 */
        KLOG_WARN_SAMPLE("[emmc] multi read lba=%u count=%zu failed, single fallback\n", lba, count);
        (void)emmc_stop_transfer();
        emmc_reset_xfer();
        timer_delay_ms(2);
        uint8_t *p = (uint8_t *)buf;
        for (size_t i = 0; i < count; i++) {
            rc = emmc_read_chunk_once(lba + (uint32_t)i, p + i * EMMC_BLOCK_SIZE, 1);
            if (rc != 0)
                rc = emmc_read_chunk_pio(lba + (uint32_t)i, p + i * EMMC_BLOCK_SIZE, 1);
            if (rc != 0) {
                emmc_reset_xfer();
                timer_delay_ms(2);
                return -1;
            }
        }
        return 0;
    }

    rc = emmc_read_chunk_pio(lba, buf, 1);
    if (rc == 0)
        return 0;
    emmc_reset_xfer();
    timer_delay_ms(5);
    return emmc_read_chunk_once(lba, buf, 1);
}

/* PIO 写：不经过 DMA，直接把数据写进 Buffer Data Port。用于 SDMA 写
   因缓冲区物理地址/边界问题不启动时的兜底。 */
static int emmc_write_chunk_pio(uint32_t lba, const void *buf, size_t count)
{
    const uint32_t *p = (const uint32_t *)buf;
    int rc;

    if (count != 1)
        return -1;

    emmc_wr16(R_BLK_SIZE_CNT, (uint16_t)EMMC_BLOCK_SIZE_REG);
    emmc_wr16(R_BLK_SIZE_CNT + 2, (uint16_t)count);
    uint32_t cmd = CMDW_R1(count == 1 ? 24 : 25) | CMD_DATA_PRESENT | XFER_BLK_CNT_EN;
    if (count > 1)
        cmd |= XFER_MULTI_BLK;
    rc = emmc_send_cmd(cmd, lba);
    if (rc != 0)
        return rc;

    for (size_t blk = 0; blk < count; blk++) {
        int i;
        for (i = 0; i < 1000; i++) {
            if (emmc_rd(R_PSTATE) & PSTATE_BUFFER_WRITE_ENABLE)
                break;
            timer_delay_us(100);
        }
        if (i == 1000) {
            KLOG_WARN("[emmc] pio write: no buffer space ps=0x%08x\n", emmc_rd(R_PSTATE));
            return -1;
        }
        for (int w = 0; w < (int)(EMMC_BLOCK_SIZE / 4); w++)
            emmc_wr(R_BUFFER, p[blk * (EMMC_BLOCK_SIZE / 4) + w]);
    }

    rc = emmc_wait_xfer();
    if (rc == 0)
        rc = emmc_wait_ready(500);
    return rc;
}

static int emmc_write_chunk_once(uint32_t lba, const void *buf, size_t count)
{
    if (!g_ready || !buf || count == 0 || count > EMMC_BLK_PAGES)
        return -1;

    size_t bytes = count * EMMC_BLOCK_SIZE;
    int rc;

    /* DWC MSHC 的 SDMA 写对源地址 512B 对齐敏感；U-Boot 用 0x400000
       这种块对齐缓冲。不对齐时先 bounce 到静态对齐缓冲。 */
    static uint8_t g_wbounce[64U * 1024U] __attribute__((aligned(4096)));
    if ((virt_to_phys(buf) & (EMMC_BLOCK_SIZE - 1)) != 0) {
        if (bytes > sizeof(g_wbounce))
            return -1;
        memcpy(g_wbounce, buf, bytes);
        buf = g_wbounce;
    }
    if (emmc_sdma_prepare(buf, bytes) != 0)
        return -1;
    emmc_wr16(R_BLK_SIZE_CNT, (uint16_t)EMMC_BLOCK_SIZE_REG);
    emmc_wr16(R_BLK_SIZE_CNT + 2, (uint16_t)count);
    uint32_t cmd = CMDW_R1(count == 1 ? 24 : 25) | CMD_DATA_PRESENT | XFER_BLK_CNT_EN | XFER_DMA_EN;
    if (count > 1)
        cmd |= XFER_MULTI_BLK;
    rc = emmc_send_cmd(cmd, lba);
    if (rc != 0)
        return rc;

    rc = emmc_wait_xfer();
    if (rc == 0) {
        if (count > 1)
            rc = emmc_stop_transfer();
        if (rc == 0)
            rc = emmc_wait_ready(500);
    }
    if (rc != 0) {
        KLOG_WARN("[emmc] sdma write lba=%u count=%zu failed int=0x%08x adma=0x%02x pstate=0x%08x\n",
                  lba, count, emmc_rd(R_INT_STS), emmc_rd(R_ADMA_ERR) & 0xFFU, emmc_rd(R_PSTATE));
        if (count == 1) {
            emmc_reset_xfer();
            timer_delay_ms(2);
            rc = emmc_write_chunk_pio(lba, buf, count);
            if (rc != 0)
                KLOG_WARN("[emmc] pio write lba=%u count=%zu failed int=0x%08x pstate=0x%08x\n", lba, count,
                          emmc_rd(R_INT_STS), emmc_rd(R_PSTATE));
        }
    }
    return rc;
}

static int emmc_write_chunk(uint32_t lba, const void *buf, size_t count)
{
    int rc = emmc_write_chunk_once(lba, buf, count);
    if (rc == 0)
        return 0;

    if (count > 1) {
        KLOG_WARN_SAMPLE("[emmc] multi write lba=%u count=%zu failed, single fallback\n", lba, count);
        (void)emmc_stop_transfer();
        emmc_reset_xfer();
        timer_delay_ms(2);
        const uint8_t *p = (const uint8_t *)buf;
        for (size_t i = 0; i < count; i++) {
            rc = emmc_write_chunk_once(lba + (uint32_t)i, p + i * EMMC_BLOCK_SIZE, 1);
            if (rc != 0) {
                emmc_reset_xfer();
                timer_delay_ms(2);
                return -1;
            }
        }
        return 0;
    }

    for (int attempt = 0; attempt < 3; attempt++) {
        rc = emmc_write_chunk_once(lba, buf, 1);
        if (rc == 0)
            return 0;
        emmc_reset_xfer();
        timer_delay_ms(5);
    }
    KLOG_WARN("[emmc] write lba=%u count=%zu failed after 3 attempts\n", lba, count);
    return -1;
}

static int emmc_read_blocks(uint32_t lba, void *buf, size_t count)
{
    uint8_t *p = (uint8_t *)buf;
    int ret = 0;

    spin_lock(&g_emmc_lock);
    while (count > 0) {
        size_t n = (count > EMMC_BLK_PAGES) ? EMMC_BLK_PAGES : count;
        ret = emmc_read_chunk(lba, p, n);
        if (ret != 0)
            break;
        lba += (uint32_t)n;
        p += n * EMMC_BLOCK_SIZE;
        count -= n;
    }
    spin_unlock(&g_emmc_lock);
    return ret;
}

static int emmc_write_blocks(uint32_t lba, const void *buf, size_t count)
{
    const uint8_t *p = (const uint8_t *)buf;
    int ret = 0;

    spin_lock(&g_emmc_lock);
    while (count > 0) {
        size_t n = (count > EMMC_BLK_PAGES) ? EMMC_BLK_PAGES : count;
        ret = emmc_write_chunk(lba, p, n);
        if (ret != 0)
            break;
        lba += (uint32_t)n;
        p += n * EMMC_BLOCK_SIZE;
        count -= n;
    }
    spin_unlock(&g_emmc_lock);
    return ret;
}


/* ── lwext4 块设备接口 ─────────────────────────────────────────────── */
#include <ext4_blockdev.h>
#include <ext4_errno.h>

static int emmc_bdev_open(struct ext4_blockdev *bdev)
{
    if (!g_ready)
        return EIO;
    bdev->bdif->ph_bcnt = g_capacity_blocks;
    if (!bdev->part_size || bdev->part_size > (uint64_t)g_capacity_blocks * EMMC_BLOCK_SIZE)
        bdev->part_size = (uint64_t)g_capacity_blocks * EMMC_BLOCK_SIZE;
    return EOK;
}

/* 用户态 read/write 的 buf 是用户虚拟地址，virt_to_phys() 拿不到正确的
   物理地址，DMA 会写坏/读 EIO；内核自测用的是 0xffff... 内核缓冲，所以
   只有用户态大文件读失败。这里把用户指针 bounce 到内核对齐缓冲。 */
#define EMMC_BOUNCE_MAX (64U * 1024U)
static uint8_t g_bdev_bounce[EMMC_BOUNCE_MAX] __attribute__((aligned(4096)));

static int emmc_ptr_is_user(const void *p)
{
    return (uintptr_t)p < 0xffff000000000000UL;
}

static int emmc_bdev_bread(struct ext4_blockdev *bdev, void *buf, uint64_t blk_id, uint32_t blk_cnt)
{
    /* lwEXT4 的 ext4_block_get 已把 part_offset 算进 blk_id，这里直接用绝对块号 */
    (void)bdev;
    size_t bytes = (size_t)blk_cnt * EMMC_BLOCK_SIZE;
    if (emmc_ptr_is_user(buf)) {
        if (bytes > sizeof(g_bdev_bounce))
            return EIO;
        if (emmc_read_blocks((uint32_t)blk_id, g_bdev_bounce, blk_cnt) != 0)
            return EIO;
        memcpy(buf, g_bdev_bounce, bytes);
        return EOK;
    }
    return emmc_read_blocks((uint32_t)blk_id, buf, blk_cnt) == 0 ? EOK : EIO;
}

static int emmc_bdev_bwrite(struct ext4_blockdev *bdev, const void *buf, uint64_t blk_id, uint32_t blk_cnt)
{
    (void)bdev;
    size_t bytes = (size_t)blk_cnt * EMMC_BLOCK_SIZE;
    if (emmc_ptr_is_user(buf)) {
        if (bytes > sizeof(g_bdev_bounce))
            return EIO;
        memcpy(g_bdev_bounce, buf, bytes);
        return emmc_write_blocks((uint32_t)blk_id, g_bdev_bounce, blk_cnt) == 0 ? EOK : EIO;
    }
    return emmc_write_blocks((uint32_t)blk_id, buf, blk_cnt) == 0 ? EOK : EIO;
}

static int emmc_bdev_close(struct ext4_blockdev *bdev)
{
    (void)bdev;
    return EOK;
}

EXT4_BLOCKDEV_STATIC_INSTANCE(g_emmc_bdev, EMMC_BLOCK_SIZE, 0, emmc_bdev_open, emmc_bdev_bread, emmc_bdev_bwrite,
                              emmc_bdev_close, NULL, NULL);

static uint32_t emmc_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t emmc_le64(const uint8_t *p)
{
    return (uint64_t)emmc_le32(p) | ((uint64_t)emmc_le32(p + 4) << 32);
}

static int emmc_setup_partition(void)
{
    uint8_t hdr[EMMC_BLOCK_SIZE];
    uint8_t ents[4 * 128];
    static const uint8_t linux_fs_guid[16] = { 0xaf, 0x3d, 0xc6, 0x0f, 0x83, 0x84, 0x72, 0x47,
                                               0x8e, 0x79, 0x3d, 0x69, 0xd8, 0x47, 0x7d, 0xe4 };

    if (emmc_read_blocks(1, hdr, 1) != 0) {
        KLOG_WARN("[emmc] GPT header read failed\n");
        return -1;
    }
    if (memcmp(hdr, "EFI PART", 8) != 0)
        return -1;

    uint64_t ent_lba = emmc_le64(hdr + 72);
    uint32_t ent_num = emmc_le32(hdr + 80);
    uint32_t ent_sz = emmc_le32(hdr + 84);
    if (ent_sz < 128 || ent_num == 0 || ent_sz > sizeof(ents))
        return -1;

    uint32_t per_block = EMMC_BLOCK_SIZE / ent_sz;
    uint32_t n = (ent_num < per_block) ? ent_num : per_block;
    uint32_t bytes = n * ent_sz;
    uint32_t blocks = (bytes + EMMC_BLOCK_SIZE - 1U) / EMMC_BLOCK_SIZE;
    if (emmc_read_blocks((uint32_t)ent_lba, ents, blocks) != 0)
        return -1;

    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *e = ents + i * ent_sz;
        if (memcmp(e, linux_fs_guid, 16) != 0)
            continue;

        uint64_t start = emmc_le64(e + 32);
        uint64_t end = emmc_le64(e + 40);
        if (end <= start)
            continue;

        uint64_t off = start * EMMC_BLOCK_SIZE;
        uint64_t size = (end - start + 1U) * EMMC_BLOCK_SIZE;

        g_emmc_bdev.part_offset = off;
        g_emmc_bdev.part_size = size;
        g_capacity_blocks = (uint32_t)((off + size) / EMMC_BLOCK_SIZE);
        KLOG_INFO("[emmc] data partition p%u: offset=%llu MiB size=%llu MiB\n", i + 1,
                  (unsigned long long)(off >> 20), (unsigned long long)(size >> 20));

        uint8_t sb[EMMC_BLOCK_SIZE];
        if (emmc_read_blocks((uint32_t)start + 2U, sb, 1) == 0) {
            KLOG_INFO("[emmc] p2 superblock magic=0x%04x incompat=0x%08x ro=0x%08x compat=0x%08x\n",
                      (unsigned)(sb[0x38] | (sb[0x39] << 8)), emmc_le32(sb + 96), emmc_le32(sb + 100),
                      emmc_le32(sb + 92));
        }
        return 0;
    }
    return -1;
}

/* 读 512B EXT_CSD（CMD8），打印写缓存/写保护/分区配置，用于判断写后 DAT 卡死
   是否与 eMMC write cache 未 flush 有关。 */
static void emmc_log_ext_csd(void)
{
    uint8_t ecsd[EMMC_BLOCK_SIZE] = { 0 };

    if (emmc_sdma_prepare(ecsd, sizeof(ecsd)) != 0)
        return;
    emmc_wr(R_BLK_SIZE_CNT, EMMC_BLOCK_SIZE_REG | (1U << 16));
    if (emmc_send_cmd(CMDW_R1(8) | CMD_DATA_PRESENT | XFER_DIR_READ | XFER_BLK_CNT_EN | XFER_DMA_EN, 0) != 0)
        return;
    if (emmc_wait_xfer() != 0)
        return;
    invalidate_dcache_range(ecsd, sizeof(ecsd));
    KLOG_INFO("[emmc] EXT_CSD rev=%u bus=%u hs=%u cache_size=%u cache_ctrl=0x%02x "
              "user_wp=0x%02x boot_wp=0x%02x part_cfg=0x%02x part_sup=0x%02x "
              "wp_grp=%u hc_erase_grp=%u erase_def=%u\n",
              ecsd[192], ecsd[183], ecsd[185], (unsigned)ecsd[249] | ((unsigned)ecsd[250] << 8), ecsd[32],
              ecsd[171], ecsd[173], ecsd[179], ecsd[180], ecsd[221], ecsd[224], ecsd[175]);
}

/* 参考 Linux sdhci_setup_host/sdhci_init：软复位后按 probe 读到的配置重建
   控制器（power/clock/bus/timing/中断），不再依赖 U-Boot 遗留状态。 */
/* tgoskits 的 HostResetHook::before_reset_all 会 assert/deassert RK3588
   SDHCI 的 CRU reset。我们的驱动之前只写 SDHCI_RESET_ALL，没有 toggle
   CRU，卡在 U-Boot 初始化过之后 CMD0/CMD1 无法重新识别。
   CRU base 0xfd7c0000，softrst con31 = 0xa7c，EMMC 的 5 条 reset 在
   bit4..8（H=4, A=5, C=6, B=7, T=8），HIWORD mask 在 bit20..。 */
#define CRU_BASE_PA          0xFD7C0000UL
#define CRU_SOFTRST_CON31    0xA7CU
#define CRU_CLKGATE_CON31    0x87CU
#define EMMC_RST_BITS        (0x1FU << 4)
#define EMMC_CLK_BITS        (0x1FU << 4) /* HCLK/ACLK/CCLK/BCLK/TMCLK, bit4..8 */

static UNUSED void emmc_cru_reset(void)
{
    uintptr_t cru = (uintptr_t)CRU_BASE_PA;
    if (platform_mmio_needs_vma())
        cru += (uintptr_t)KERNEL_VMA;

    volatile uint32_t *reg = (volatile uint32_t *)(cru + CRU_SOFTRST_CON31);
    write32(EMMC_RST_BITS | (EMMC_RST_BITS << 16), reg);
    for (int i = 0; i < 100; i++)
        (void)read32(reg);
    timer_delay_us(5);
    write32(EMMC_RST_BITS << 16, reg);
    timer_delay_us(100);

    /* CRU reset 之后确保 EMMC 的 5 个时钟 gate 都打开（HIWORD mask：
       写 bit16+n 清 gate n）。 */
    volatile uint32_t *gate = (volatile uint32_t *)(cru + CRU_CLKGATE_CON31);
    write32(EMMC_CLK_BITS << 16, gate);
    timer_delay_us(10);
}

static void emmc_controller_init(void)
{
    emmc_wr8(R_SW_RESET, SDHCI_RESET_ALL);
    for (int i = 0; i < 1000; i++) {
        if (!(emmc_rd8(R_SW_RESET) & SDHCI_RESET_ALL))
            break;
        timer_delay_us(100);
    }

    emmc_wr8(R_PWR_CTL, 0x0FU);
    timer_delay_ms(1);
    emmc_wr8(R_TIMEOUT_CTL, 0x0EU);
    emmc_wr(R_CLK_CTL, 0x000E0007U); /* 200 MHz */
    timer_delay_ms(2);
    emmc_wr(R_HOST_CTL1, 0x0D24U);   /* 8-bit + HS + SDMA */
    emmc_wr16(R_HOST_CTL2, 0x0083U);
    emmc_wr(R_INT_STS_EN, 0x03F0FEFFU);
    emmc_wr(R_INT_SIG_EN, 0);
    emmc_wr(R_INT_STS, 0xFFFFFFFFU);
}

/* eMMC 的写保护是按 write-protect group 管理的。EXT_CSD[221] HC_WP_GRP_SIZE
   乘以 EXT_CSD[224] HC_ERASE_GRP_SIZE 得到组大小；这颗卡实测是 16 * 512 KiB
   = 8 MiB。用 4 MiB 步长（<= 组大小）覆盖整个分区，把 vendor 镜像留下的
   CMD28 保护全部清掉。CMD29 对未保护组是空操作。 */
/* 读 4 字节写保护状态（CMD30 status / CMD31 type），PIO。 */
static int emmc_wp_query_word(uint32_t opcode, uint32_t lba, uint32_t *out)
{
    uint32_t cmd, sts;
    int i;

    if (emmc_wait_idle(100) != 0)
        return -1;
    emmc_wr(R_INT_STS, 0xFFFFFFFFU);
    /* CMD30/CMD31 的 argument 是写保护地址；不写 ARG1 会去查上一条命令
       留下的地址（诊断路径里“状态读回来不对”多半是这个）。 */
    emmc_wr(R_ARG1, lba);
    emmc_wr(R_BLK_SIZE_CNT, 4U | (1U << 16));
    cmd = CMDW_R1(opcode) | CMD_DATA_PRESENT | XFER_DIR_READ | XFER_BLK_CNT_EN;
    emmc_wr16(R_XFER_MODE_CMD, (uint16_t)cmd);
    emmc_wr16(R_CMD, (uint16_t)(cmd >> 16));
    for (i = 0; i < 1000; i++) {
        sts = emmc_rd(R_INT_STS);
        if (sts & INT_DATA_ERR_MASK)
            break;
        if (sts & (INT_XFER_CMPL | (1U << 5))) /* DATA_AVAIL */
            break;
        timer_delay_us(100);
    }
    if (sts & INT_DATA_ERR_MASK) {
        KLOG_WARN("[emmc-wp] cmd%u int=0x%08x ps=0x%08x\n", opcode, sts, emmc_rd(R_PSTATE));
        emmc_wr(R_INT_STS, 0xFFFFFFFFU);
        return -1;
    }
    *out = emmc_rd(R_BUFFER);
    emmc_wait_xfer();
    return 0;
}

static UNUSED void emmc_wp_query(uint32_t lba)
{
    uint32_t status = 0, type = 0;
    int rc1 = emmc_wp_query_word(30, lba, &status);
    int rc2 = emmc_wp_query_word(31, lba, &type);
    KLOG_INFO("[emmc-wp] lba=%u status(rc=%d)=0x%08x type(rc=%d)=0x%08x\n", lba, rc1, status, rc2, type);
}

static UNUSED void emmc_clear_wp_range(uint32_t start_lba, uint32_t blocks)
{
    const uint32_t step = 8192; /* 4 MiB = 8192 blocks */
    uint32_t lba = start_lba & ~(step - 1U);
    uint32_t end = start_lba + blocks;
    uint32_t groups = 0, failed = 0;

    for (; lba < end; lba += step) {
        uint32_t r1;
        int rc = emmc_send_cmd(CMDW_R1B(29), lba);
        r1 = emmc_rd(R_RESP0);
        /* CMD29 的 argument 是块地址（LBA），不是字节地址；R1 的
           OUT_OF_RANGE 等错误位必须检查，否则会把“没清掉”当成成功。 */
        if (rc != 0 || (r1 & 0xFFF80000U))
            failed++;
        groups++;
    }
    KLOG_INFO("[emmc] cleared write protection: %u groups, %u failed (4 MiB step)\n", groups, failed);
}

/* ADMA2 写：Linux/DWC MSHC 默认的写数据面。SDMA 写在 DWC MSHC 上
   可能不启动数据阶段，用 ADMA2 描述符表试。 */
static uint8_t g_adma_table[64] __attribute__((aligned(64)));

static UNUSED int emmc_write_chunk_adma(uint32_t lba, const void *buf)
{
    struct adma2_desc {
        uint16_t attr;
        uint16_t len;
        uint32_t addr;
    } __attribute__((packed));
    struct adma2_desc *d = (struct adma2_desc *)g_adma_table;
    uint64_t pa = virt_to_phys(buf);
    uint64_t tpa = virt_to_phys(g_adma_table);
    uint32_t cmd;
    int rc;

    if (!buf || (pa >> 32) != 0 || (tpa >> 32) != 0)
        return -1;
    d[0].attr = 0x21; /* TRAN | VALID */
    d[0].len = EMMC_BLOCK_SIZE;
    d[0].addr = (uint32_t)pa;
    d[1].attr = 0x03; /* NOP | END | VALID */
    d[1].len = 0;
    d[1].addr = 0;
    clean_and_invalidate_dcache_range(g_adma_table, sizeof(g_adma_table));
    clean_and_invalidate_dcache_range((void *)buf, EMMC_BLOCK_SIZE);

    if (emmc_wait_idle(100) != 0)
        return -1;
    emmc_wr(R_INT_STS, 0xFFFFFFFFU);
    emmc_wr(R_HOST_CTL1, (emmc_rd(R_HOST_CTL1) & ~HCTL_DMA_MASK) | HCTL_DMA_ADMA32);
    emmc_wr(R_ADMA_ADDR, (uint32_t)tpa);
    emmc_wr(R_ADMA_ADDR_HI, 0);
    emmc_wr(R_ARG1, lba);
    emmc_wr(R_BLK_SIZE_CNT, EMMC_BLOCK_SIZE_REG | (1U << 16));
    cmd = CMDW_R1(24) | CMD_DATA_PRESENT | XFER_BLK_CNT_EN | XFER_DMA_EN;
    emmc_wr16(R_XFER_MODE_CMD, (uint16_t)cmd);
    emmc_wr16(R_CMD, (uint16_t)(cmd >> 16));
    rc = emmc_wait_xfer();
    if (rc == 0)
        rc = emmc_wait_ready(500);
    return rc;
}

/* U-Boot 的 mmc write 用 CMD25（多块命令）而不是 CMD24。某些卡/控制器
   组合单块 CMD24 不启动数据阶段，用 CMD25 + 手动 CMD12 试。 */
static UNUSED int emmc_write_chunk_cmd25(uint32_t lba, const void *buf)
{
    uint32_t cmd, sts;
    int rc;

    if (emmc_sdma_prepare(buf, EMMC_BLOCK_SIZE) != 0)
        return -1;
    emmc_wr(R_ARG1, lba); /* 与 emmc_write_chunk_adma() 一致；漏了会写错块 */
    emmc_wr(R_BLK_SIZE_CNT, EMMC_BLOCK_SIZE_REG | (1U << 16));
    cmd = CMDW_R1(25) | CMD_DATA_PRESENT | XFER_BLK_CNT_EN | XFER_DMA_EN | XFER_MULTI_BLK;
    emmc_wr16(R_XFER_MODE_CMD, (uint16_t)cmd);
    emmc_wr16(R_CMD, (uint16_t)(cmd >> 16));
    sts = 0;
    rc = emmc_wait_xfer();
    if (rc == 0) {
        /* 多块传输结束后卡仍在 data state，手动 CMD12。 */
        rc = emmc_send_cmd(CMDW_R1B(12), 0);
        if (rc == 0)
            rc = emmc_wait_ready(500);
    }
    (void)sts;
    return rc;
}

#if EMMC_WP_PROBE
static void emmc_wp_probe(uint32_t lba)
{
    static uint8_t buf[EMMC_BLOCK_SIZE] __attribute__((aligned(64)));
    static uint8_t orig[EMMC_BLOCK_SIZE] __attribute__((aligned(64)));
    int rc, rrc;

    rc = emmc_read_blocks(lba, orig, 1);
    KLOG_INFO("[emmc-adma] lba=%u read rc=%d\n", lba, rc);
    if (rc != 0)
        return;
    for (uint32_t i = 0; i < EMMC_BLOCK_SIZE; i++)
        buf[i] = (uint8_t)(0x6D ^ i);
    rc = emmc_write_chunk_adma(lba, buf);
    KLOG_INFO("[emmc-adma] lba=%u write rc=%d\n", lba, rc);
    if (rc == 0) {
        rrc = emmc_read_blocks(lba, buf, 1);
        KLOG_INFO("[emmc-adma] lba=%u readback rc=%d match=%d\n", lba, rrc,
                  rrc == 0 && memcmp(buf, orig, 0) != 0);
        (void)emmc_write_chunk_adma(lba, orig);
    }
}
#endif

/* 完整卡片重新初始化（400 kHz 识别 -> HS_TIMING=1 -> 8-bit -> 50 MHz）。
   U-Boot 把卡留在 HS200，但它自己的驱动会从 CMD0 重新识别；我们只 reset
   控制器不重init卡，卡可能停在半切换状态，表现为某些 LBA 的 CMD24 数据
   阶段不启动。按 Linux mmc core 的顺序重来一遍。 */
static int emmc_card_hs_init(void)
{
    uint32_t rca = 1, ocr = 0, r1;
    int rc;

    /* tgoskits 的顺序：先把控制器切到 400 kHz，并在 SD clock 输出门控时
       配好 RK3588 low-speed vendor DLL（BYPASS|START / RXCLK ORI_GATE /
       MISC_CON INTCLK_EN），再做 CMD0/CMD1。之前没配这些，CMD1 一直 busy。 */
    if (emmc_set_clock_div(250) != 0)
        return -1;
    emmc_configure_hs_vendor();
    emmc_wr16(R_HOST_CTL2, 0x0008); /* 固定 1.8V eMMC：VDD_180 */
    emmc_wr(R_HOST_CTL1, emmc_rd(R_HOST_CTL1) & ~(HCTL_DAT_8BIT | HCTL_HS_EN));
    timer_delay_ms(2);

    /* 先探一下 CMD8：如果这其实是 SD 卡，CMD1 永远不会有 OCR。 */
    {
        int r8 = emmc_send_cmd(CMD_IDX(8) | CMD_RESP_48 | CMD_CRC_EN | CMD_IDX_EN, 0x1AAU);
        KLOG_INFO("[emmc] init: CMD8 rc=%d r1=0x%08x\n", r8, emmc_rd(R_RESP0));
    }

    {
        int r5 = emmc_send_cmd(CMDW_R1B(5), 1U << 16);
        KLOG_INFO("[emmc] init: CMD5 awake rc=%d r1=0x%08x\n", r5, emmc_rd(R_RESP0));
    }
    rc = emmc_send_cmd(CMD_IDX(0), 0);
    KLOG_INFO("[emmc] init: CMD0 rc=%d\n", rc);
    if (rc != 0)
        return -1;
    {
        int r13 = emmc_send_cmd(CMDW_R1(13), 1U << 16);
        KLOG_INFO("[emmc] init: CMD13-after-CMD0 rc=%d r1=0x%08x\n", r13, emmc_rd(R_RESP0));
    }

    /* 扫一遍常见 CMD1 电压/HCS 组合；只要有一个把 busy 位置起来就继续。 */
    {
        static const uint32_t args[] = {
            0x40FF8080U, 0xC0FF8080U, 0x80FF8080U, 0x40FF8000U, 0xC0FF8000U,
            0x40000080U, 0x00000080U, 0x00008000U,
        };
        for (unsigned a = 0; a < sizeof(args) / sizeof(args[0]) && !(ocr & 0x80000000U); a++) {
            for (int i = 0; i < 50; i++) {
                if (emmc_send_cmd(CMD_IDX(1) | CMD_RESP_48, args[a]) == 0) {
                    ocr = emmc_rd(R_RESP0);
                    if (ocr & 0x80000000U)
                        break;
                }
                timer_delay_ms(10);
            }
            KLOG_INFO("[emmc] init: CMD1 arg=0x%08x -> ocr=0x%08x\n", args[a], ocr);
        }
    }
    KLOG_INFO("[emmc] init: CMD1 ocr=0x%08x\n", ocr);
    if (!(ocr & 0x80000000U))
        return -1;

    rc = emmc_send_cmd(CMD_IDX(2) | CMD_RESP_136 | CMD_CRC_EN | CMD_IDX_EN, 0);
    if (rc != 0) {
        KLOG_WARN("[emmc] init: CMD2 rc=%d\n", rc);
        return -1;
    }
    rc = emmc_send_cmd(CMDW_R1(3), 1U << 16);
    if (rc != 0) {
        KLOG_WARN("[emmc] init: CMD3 rc=%d\n", rc);
        return -1;
    }
    r1 = emmc_rd(R_RESP0);
    rca = (r1 >> 16) & 0xFFFFU;
    if (rca == 0)
        return -1;
    if (emmc_send_cmd(CMD_IDX(9) | CMD_RESP_136 | CMD_CRC_EN | CMD_IDX_EN, rca << 16) != 0) {
        KLOG_WARN("[emmc] init: CMD9 failed\n");
        return -1;
    }
    rc = emmc_send_cmd(CMDW_R1B(7), rca << 16);
    KLOG_INFO("[emmc] init: CMD7 rca=%u rc=%d r1=0x%08x\n", rca, rc, emmc_rd(R_RESP0));
    if (rc != 0)
        return -1;

    rc = emmc_send_cmd(CMDW_R1B(6), (1U << 24) | (1U << 16) | (185U << 8));
    r1 = emmc_rd(R_RESP0);
    KLOG_INFO("[emmc] init: HS_TIMING rc=%d r1=0x%08x\n", rc, r1);
    if (rc != 0)
        return -1;
    timer_delay_ms(10);
    rc = emmc_send_cmd(CMDW_R1B(6), (1U << 24) | (3U << 16) | (183U << 8));
    r1 = emmc_rd(R_RESP0);
    KLOG_INFO("[emmc] init: BUS_WIDTH rc=%d r1=0x%08x\n", rc, r1);
    if (rc != 0)
        return -1;
    timer_delay_ms(1);

    emmc_wr(R_HOST_CTL1, emmc_rd(R_HOST_CTL1) | HCTL_DAT_8BIT | HCTL_HS_EN);
    emmc_wr16(R_HOST_CTL2, 0x0001);
    if (emmc_set_clock_div(2) != 0) /* 50 MHz */
        return -1;
    timer_delay_ms(5);
    if (emmc_wait_ready(500) != 0)
        return -1;
    g_rca = rca;
    KLOG_INFO("[emmc] init done: RCA=%u, HS 50 MHz 8-bit\n", rca);
    return 0;
}

/* 实测：CMD29 的 argument 是字节地址（0x100400 清掉 LBA2050 所在组）。
   按 8 MiB 组大小、在 LBA34 暖写之后逐组清，覆盖 1 GiB 的 ext4 范围。 */
static UNUSED void emmc_clear_wp_byte(uint32_t start_lba, uint32_t blocks)
{
    const uint32_t step = 16384; /* 8 MiB */
    uint32_t lba = start_lba & ~(step - 1U);
    uint32_t end = start_lba + blocks;
    uint32_t groups = 0, failed = 0;

    for (; lba < end; lba += step) {
        uint32_t arg = lba * EMMC_BLOCK_SIZE;
        int rc = emmc_send_cmd(CMDW_R1B(29), arg);
        uint32_t r1 = emmc_rd(R_RESP0);
        if (rc != 0 || (r1 & 0xFFF80000U))
            failed++;
        groups++;
        timer_delay_ms(1);
    }
    KLOG_INFO("[emmc] CMD29 byte clear: %u groups, %u failed\n", groups, failed);
}

static int emmc_probe(const device_t *dev)
{
    (void)dev;

    g_base = (uintptr_t)EMMC_BASE_PA;
    if (platform_mmio_needs_vma())
        g_base += (uintptr_t)KERNEL_VMA;

    KLOG_INFO("[emmc] SDHCI base=0x%lx PSTATE=0x%08x HOST_CTL=0x%08x CLK_CTL=0x%08x CAP=0x%08x/0x%08x\n",
              (unsigned long)g_base, emmc_rd(R_PSTATE), emmc_rd(R_HOST_CTL1), emmc_rd(R_CLK_CTL),
              emmc_rd(R_CAP1), emmc_rd(R_CAP2));
    KLOG_INFO("[emmc] ver=0x%04x HOST_CTL2=0x%04x\n", emmc_rd16(0xFE), emmc_rd16(R_HOST_CTL2));
    /* Linux SDHCI_QUIRK_BROKEN_TIMEOUT_VAL：DWC MSHC 用 0x2E 的数据超时，写必须给最大值 */
    emmc_wr8(R_TIMEOUT_CTL, 0x0E);

    if (!(emmc_rd(R_PSTATE) & PSTATE_CARD_INSERTED)) {
        KLOG_WARN("[emmc] no card detected\n");
        return 0;
    }

#if EMMC_INHERIT_SELECTED
    /* U-Boot mmc dev/write 之后卡是 selected+TRAN；不要再发 CMD7/CMD16/
       CMD0/CMD6，这些会把控制器带进写不动的状态。直接读 GPT + rw 挂载。 */
    g_ready = true;
    g_rca = 1;
    emmc_wr(R_INT_STS_EN, 0x03F0FEFFU);
    emmc_wr(R_INT_SIG_EN, 0);
    emmc_wr(R_INT_STS, INT_CLEAR_ALL);
    KLOG_INFO("[emmc] inherit selected card (no CMD7/CMD16/reset)\n");
    if (emmc_setup_partition() != 0) {
        KLOG_WARN("[emmc] GPT read failed\n");
        g_ready = false;
        return 0;
    }
    if (block_register_data(&g_emmc_bdev, "emmc") != 0) {
        g_ready = false;
        return 0;
    }
    (void)fs_mount_data_device();
    KLOG_INFO("[emmc] data disk ready (%u blocks)\n", g_capacity_blocks);
    return 0;
#endif

#if EMMC_WRITE_ONLY_TEST
    /* U-Boot mmc write 之后直接 go，内核第一条数据命令就是写（不 CMD7/
       不 CMD16/不读），隔离控制器状态差异。 */
    {
        static uint8_t wb[EMMC_BLOCK_SIZE] __attribute__((aligned(512)));
        static uint8_t rb[EMMC_BLOCK_SIZE] __attribute__((aligned(512)));
        g_ready = true;
        g_rca = 1;
        for (uint32_t i = 0; i < EMMC_BLOCK_SIZE; i++)
            wb[i] = (uint8_t)(0x5A ^ i);
        KLOG_INFO("[emmc-wo] write34 rc=%d\n", emmc_write_chunk_once(34, wb, 1));
        KLOG_INFO("[emmc-wo] read34 rc=%d\n", emmc_read_blocks(34, rb, 1));
    }
    return 0;
#endif

    emmc_wr(R_INT_STS_EN, 0x03F0FEFFU); /* 关 bit8 CARD_INT（eMMC DAT1 是数据线）；开 data error 位 */
    emmc_wr(R_INT_SIG_EN, 0);
    emmc_wr(R_INT_STS, INT_CLEAR_ALL);

    g_ready = true;
#if !EMMC_SKIP_RESET
    emmc_controller_init();
#else
    KLOG_INFO("[emmc] skip controller reset (keep U-Boot HS200 state)\n");
#endif

    /* U-Boot 已初始化卡；这里只 CMD7 重选，不 CMD0/CMD1。 */
    uint32_t rca = 0;
    for (uint32_t r = 1; r <= 16; r++) {
        if (emmc_send_cmd(CMDW_R1B(7), r << 16) != 0)
            continue;
        uint32_t r1 = emmc_rd(R_RESP0);
        KLOG_INFO("[emmc] CMD7 r=%u r1=0x%08x state=%u\n", r, r1, (r1 >> 9) & 0xFU);
        if (r1 != 0 && (r1 & 0xFFF80000U) == 0) {
            rca = r;
            g_rca = r;
            break;
        }
    }
    if (!rca) {
        /* U-Boot 可能把卡留在 HS 52MHz，而 reset 后 host 是 HS200 200MHz，
           时序不匹配 -> CMD7 无响应。把 host 降到 HS 50MHz 再选一次。 */
        KLOG_INFO("[emmc] CMD7 failed; retry host at HS 50 MHz\n");
        (void)emmc_set_clock_div(2);
        emmc_wr16(R_HOST_CTL2, 0x0001);
        emmc_wr(R_HOST_CTL1, emmc_rd(R_HOST_CTL1) | HCTL_DAT_8BIT | HCTL_HS_EN);
        timer_delay_ms(5);
        for (uint32_t r = 1; r <= 16; r++) {
            if (emmc_send_cmd(CMDW_R1B(7), r << 16) != 0)
                continue;
            uint32_t r1 = emmc_rd(R_RESP0);
            if (r1 != 0 && (r1 & 0xFFF80000U) == 0) {
                rca = r;
                g_rca = r;
                break;
            }
        }
        KLOG_INFO("[emmc] HS retry rca=%u\n", rca);
    }
    if (!rca) {
        KLOG_WARN("[emmc] CMD7 no response; card likely idle, full init\n");
        if (emmc_card_hs_init() == 0)
            rca = g_rca;
    }
    if (!rca) {
        KLOG_WARN("[emmc] card select failed\n");
        g_ready = false;
        return 0;
    }
    KLOG_INFO("[emmc] selected RCA=%u\n", rca);

    if (emmc_setup_partition() != 0) {
        g_ready = false;
        return 0;
    }
    emmc_log_ext_csd();

    /* 50 MHz high-speed：写方向只有在这个模式下稳定。 */
    if (emmc_switch_to_hs() != 0)
        KLOG_WARN("[emmc] HS mode switch failed; /data writes may fail\n");

    /* 先不做全分区 CMD29：失败的 CMD29 会把卡带进坏状态。 */

    /* HS 模式下先把 block length / block count 设好，再暖写。 */
    KLOG_INFO("[emmc] pre-write CMD16 r1=0x%08x\n",
              emmc_send_cmd(CMDW_R1(16), EMMC_BLOCK_SIZE) == 0 ? emmc_rd(R_RESP0) : 0xFFFFFFFFU);
    KLOG_INFO("[emmc] pre-write CMD23 r1=0x%08x\n",
              emmc_send_cmd(CMDW_R1(23), 1) == 0 ? emmc_rd(R_RESP0) : 0xFFFFFFFFU);

    /* 诊断：写模式到 LBA34，读回看数据是否真的落盘。 */
    {
        static uint8_t wb[EMMC_BLOCK_SIZE] __attribute__((aligned(512)));
        static uint8_t rb[EMMC_BLOCK_SIZE] __attribute__((aligned(512)));
        for (uint32_t i = 0; i < EMMC_BLOCK_SIZE; i++)
            wb[i] = (uint8_t)(0x5A ^ i);
        int wrc = emmc_write_chunk_once(34, wb, 1);
        KLOG_INFO("[emmc] pattern write34 rc=%d\n", wrc);
        int rrc = emmc_read_blocks(34, rb, 1);
        KLOG_INFO("[emmc] pattern read34 rc=%d match=%d\n", rrc,
                  rrc == 0 && memcmp(rb, wb, EMMC_BLOCK_SIZE) == 0);
    }

    if (emmc_send_cmd(CMDW_R1(16), EMMC_BLOCK_SIZE) == 0)
        KLOG_INFO("[emmc] CMD16 r1=0x%08x\n", emmc_rd(R_RESP0));
    else
        KLOG_WARN("[emmc] CMD16 failed\n");

    if (block_register_data(&g_emmc_bdev, "emmc") != 0) {
        KLOG_WARN("[emmc] block_register_data failed\n");
        g_ready = false;
        return 0;
    }

    /* STORAGE 阶段先于 fs_init()：这里主动挂一次 /data，避免 fs_init 早于
       本 probe 时 block_data_device() 还是 NULL 导致 /data 永远空着。 */
    (void)fs_mount_data_device();

    KLOG_INFO("[emmc] data disk ready (%u blocks)\n", g_capacity_blocks);
    return 0;
}

DRIVER_ENTRY(driver_emmc_sdhci) = {
    .name = "emmc-sdhci",
    .cls = DRV_STORAGE,
    .phase = DRV_PHASE_STORAGE,
    .start_phase = DRV_PHASE_COUNT,
    .probe = emmc_probe,
};
