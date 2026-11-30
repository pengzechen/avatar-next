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

   二、reboot 的硬件复位路径
   ────────────────────────────────────────────────────────────────
   vendor OpenSBI 的 SBI SRST COLD_REBOOT 在 K3 上会挂死在 M-mode，所以
   `platform_reboot()` 先调用 `platform_watchdog_force_reset()`：把 timeout
   调到最小、重新使能“计数 + 复位”，让看门狗把整机复位。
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

#define K3_MPMU_BASE      0xD4050000UL /* vendor DT 的第二个 reg */
#define K3_MPMU_APRR      0x1020U
#define K3_MPMU_APRR_WDTR (1U << 4) /* negate hardware reset to the WDT */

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
   platform_watchdog_force_reset — reboot 的硬件复位路径

   vendor OpenSBI 的 SBI SRST COLD_REBOOT 在 K3 上会挂死在 M-mode（实测：
   执行 reboot 后整机无响应、也不复位），所以 platform_reboot() 把平台
   复位放在最前面：K3 直接走看门狗复位，不再碰 SBI SRST。

   序列与 vendor Linux 的 spa_wdt_restart_handler() 一致：
     WSR=0（清状态）→ WMR=1（最小超时）→ WMER=3（计数+复位）→
     WCR=1（重装）→ MPMU_APRR |= WDTR（不要屏蔽 WDT 复位）→ 等复位。
*/
void platform_watchdog_force_reset(void)
{
    uintptr_t mpmu;

    if (g_k3_wdt_base == 0)
        g_k3_wdt_base = device_mmio(K3_WDT_BASE);
    mpmu = device_mmio(K3_MPMU_BASE);

    k3_wdt_write(K3_WDT_STATUS, 0);
    k3_wdt_write(K3_WDT_TIMEOUT, 0x1); /* 最小超时 */
    k3_wdt_write(K3_WDT_ENABLE, 0x3);  /* 计数 + 复位/中断 */
    k3_wdt_write(K3_WDT_WCR, 0x1);     /* 重装计数器 */

    write32(read32((const volatile void *)(mpmu + K3_MPMU_APRR)) | K3_MPMU_APRR_WDTR,
            (volatile void *)(mpmu + K3_MPMU_APRR));

    for (;;)
        __asm__ volatile("wfi" ::: "memory");
}

/* ══════════════════════════════════════════════════════════════════
   风扇：Sensylink CTF2301 @ I2C6 (地址 0x4c)
   ──────────────────────────────────────────────────────────────────
   板载风扇由 CTF2301（LM63 兼容的 I2C 温控/风扇芯片）驱动：
     CONFIG_FAN(0x4A) = 0x20  → 手动模式，PWM 寄存器可写
     PWM_VALUE(0x4C)  = 0..255 → 占空比（0 停转，255 全速）

   I2C6 控制器是 K1/K3 自定义 IP，寄存器时序照搬 U-Boot 的
   drivers/i2c/k1_i2c.c（这块板子的 U-Boot 实测可用）：
     - APBC 0xD4015060：bit0 总线时钟、bit1 功能时钟、bit2 复位；
       需要一次复位脉冲；
     - 功能时钟父时钟（mux=0 的 pll1_d78_31p5）由 MPMU_ACGR bit6 门控；
     - 控制器内部 reset（IUE→UR→IUE）后，逐字节 START/STOP/TB，
       等 ITE 置位、清 ITE、等 ACKNAK 清零。

   注意：如果开发板没有彻底断电（CTF2301 一直供电），它可能停留在
   上一次的状态，导致 I2C 传输失败；内核每次启动都会重新初始化。
   ══════════════════════════════════════════════════════════════════ */

#define K3_PINCTRL_BASE 0xD401E000UL
#define K3_APBC_BASE    0xD4015000UL
#define K3_MPMU_BASE    0xD4050000UL

#define K3_I2C6_BASE 0xD4018800UL
#define K3_I2C_ICR   0x00U
#define K3_I2C_ISR   0x04U
#define K3_I2C_IDBR  0x0CU
#define K3_I2C_ILCR  0x10U
#define K3_I2C_IWCR  0x14U
#define K3_I2C_IRCR  0x18U
#define K3_I2C_IBMR  0x1CU

#define K3_ICR_START  (1U << 0)
#define K3_ICR_STOP   (1U << 1)
#define K3_ICR_ACKNAK (1U << 2)
#define K3_ICR_TB     (1U << 3)
#define K3_ICR_UR     (1U << 10)
#define K3_ICR_SCLE   (1U << 13)
#define K3_ICR_IUE    (1U << 14)
#define K3_ICR_ITEIE  (1U << 19)
#define K3_ICR_IRFIE  (1U << 20)
#define K3_ICR_GCD    (1U << 21)
#define K3_ICR_BEIE   (1U << 22)
#define K3_ICR_ALDIE  (1U << 18)

/* 与 U-Boot 相同的 100kHz 标准模式配置 */
#define K3_ICR_INIT (K3_ICR_BEIE | K3_ICR_IRFIE | K3_ICR_ITEIE | K3_ICR_GCD | K3_ICR_SCLE)
#define K3_ISR_INIT 0x01FDE000U

#define K3_ISR_ACKNAK (1U << 14)
#define K3_ISR_IBB    (1U << 16)
#define K3_ISR_ITE    (1U << 19)
#define K3_ISR_IRF    (1U << 20)

#define K3_FAN_ADDR       0x4CU /* CTF2301 I2C 地址 */
#define K3_FAN_REG_CFG    0x4AU /* CONFIG_FAN */
#define K3_FAN_REG_PWM    0x4CU /* PWM_VALUE */
#define K3_FAN_CFG_MANUAL 0x20U /* 手动模式 */
#define K3_FAN_PWM_DUTY   0x10U /* 静音档：16/255 ≈ 6% */

static uintptr_t g_k3_i2c6;

static uint32_t k3_i2c_rd(uint32_t off)
{
    return read32((const volatile void *)(g_k3_i2c6 + off));
}

static void k3_i2c_wr(uint32_t off, uint32_t val)
{
    write32(val, (volatile void *)(g_k3_i2c6 + off));
}

/* 早期延时：timer 尚未初始化，直接用 rdtime（24MHz） */
static void k3_delay_us(uint32_t us)
{
    uint64_t start, now;

    __asm__ volatile("rdtime %0" : "=r"(start));
    do {
        __asm__ volatile("rdtime %0" : "=r"(now));
    } while (now - start < (uint64_t)us * 24ULL);
}

static bool k3_i2c_wait_set(uint32_t mask, uint32_t us)
{
    for (uint32_t i = 0; i < us; i++) {
        if (k3_i2c_rd(K3_I2C_ISR) & mask)
            return true;
        k3_delay_us(1);
    }
    return false;
}

static bool k3_i2c_wait_clear(uint32_t mask, uint32_t us)
{
    for (uint32_t i = 0; i < us; i++) {
        if (!(k3_i2c_rd(K3_I2C_ISR) & mask))
            return true;
        k3_delay_us(1);
    }
    return false;
}

/* 控制器内部复位，等价于 U-Boot 的 i2c_reset() */
static void k3_i2c_reset(void)
{
    uint32_t v;

    v = k3_i2c_rd(K3_I2C_ICR);
    k3_i2c_wr(K3_I2C_ICR, v & ~K3_ICR_IUE);
    k3_delay_us(10);

    v = k3_i2c_rd(K3_I2C_ICR);
    k3_i2c_wr(K3_I2C_ICR, v | K3_ICR_UR);
    k3_delay_us(100);

    v = k3_i2c_rd(K3_I2C_ICR);
    k3_i2c_wr(K3_I2C_ICR, v & ~K3_ICR_IUE);

    k3_i2c_wr(K3_I2C_ISR, 0);
    k3_i2c_wr(K3_I2C_ICR, K3_ICR_INIT);

    /* U-Boot 的可用值：标准模式时序 + glitch fix */
    k3_i2c_wr(K3_I2C_ILCR, 0x082CBB56);
    k3_i2c_wr(K3_I2C_IWCR, 0x0000143A);
    k3_i2c_wr(K3_I2C_IRCR, 0x00000109);

    k3_i2c_wr(K3_I2C_ISR, K3_ISR_INIT);

    v = k3_i2c_rd(K3_I2C_ICR);
    k3_i2c_wr(K3_I2C_ICR, v | K3_ICR_IUE);
    k3_delay_us(100);
}

/* 发送一个字节（U-Boot i2c_transfer 的 WRITE 分支） */
static int k3_i2c_write_byte(uint8_t data, bool start, bool stop)
{
    uint32_t v;

    if (!k3_i2c_wait_clear(K3_ISR_IBB, 10000))
        return -1;

    v = k3_i2c_rd(K3_I2C_ICR);
    k3_i2c_wr(K3_I2C_ICR, v & ~K3_ICR_START);
    v = k3_i2c_rd(K3_I2C_ICR);
    k3_i2c_wr(K3_I2C_ICR, v & ~K3_ICR_STOP);

    k3_i2c_wr(K3_I2C_IDBR, data);

    if (start) {
        v = k3_i2c_rd(K3_I2C_ICR);
        k3_i2c_wr(K3_I2C_ICR, v | K3_ICR_START);
    }
    if (stop) {
        v = k3_i2c_rd(K3_I2C_ICR);
        k3_i2c_wr(K3_I2C_ICR, v | K3_ICR_STOP);
    }

    v = k3_i2c_rd(K3_I2C_ICR);
    k3_i2c_wr(K3_I2C_ICR, v & ~K3_ICR_ALDIE);
    v = k3_i2c_rd(K3_I2C_ICR);
    k3_i2c_wr(K3_I2C_ICR, v | K3_ICR_TB);

    if (!k3_i2c_wait_set(K3_ISR_ITE, 10000))
        return -2;

    /* 写 1 清 ITE */
    v = k3_i2c_rd(K3_I2C_ISR);
    k3_i2c_wr(K3_I2C_ISR, v | K3_ISR_ITE);

    /* 等从机 ACK */
    if (!k3_i2c_wait_clear(K3_ISR_ACKNAK, 10000))
        return -3;

    return 0;
}

/* 读一个字节（U-Boot i2c_transfer 的 READ 分支） */
static int k3_i2c_read_byte(uint8_t *data, bool start, bool stop, bool nak)
{
    uint32_t v;

    if (!k3_i2c_wait_clear(K3_ISR_IBB, 10000))
        return -1;

    v = k3_i2c_rd(K3_I2C_ICR);
    k3_i2c_wr(K3_I2C_ICR, v & ~K3_ICR_START);
    v = k3_i2c_rd(K3_I2C_ICR);
    k3_i2c_wr(K3_I2C_ICR, v & ~K3_ICR_STOP);

    if (start) {
        v = k3_i2c_rd(K3_I2C_ICR);
        k3_i2c_wr(K3_I2C_ICR, v | K3_ICR_START);
    }
    if (stop) {
        v = k3_i2c_rd(K3_I2C_ICR);
        k3_i2c_wr(K3_I2C_ICR, v | K3_ICR_STOP);
    }
    if (nak) {
        v = k3_i2c_rd(K3_I2C_ICR);
        k3_i2c_wr(K3_I2C_ICR, v | K3_ICR_ACKNAK);
    }

    v = k3_i2c_rd(K3_I2C_ICR);
    k3_i2c_wr(K3_I2C_ICR, v & ~K3_ICR_ALDIE);
    v = k3_i2c_rd(K3_I2C_ICR);
    k3_i2c_wr(K3_I2C_ICR, v | K3_ICR_TB);

    if (!k3_i2c_wait_set(K3_ISR_IRF, 10000))
        return -2;

    *data = (uint8_t)k3_i2c_rd(K3_I2C_IDBR);

    v = k3_i2c_rd(K3_I2C_ISR);
    k3_i2c_wr(K3_I2C_ISR, v | K3_ISR_IRF);

    return 0;
}

/* 写一个 8 位寄存器：reset → addr+W → reg → data+STOP */
static int k3_i2c_write_reg(uint8_t addr, uint8_t reg, uint8_t val)
{
    int rc;

    k3_i2c_reset();
    rc = k3_i2c_write_byte((uint8_t)(addr << 1), true, false);
    if (rc == 0)
        rc = k3_i2c_write_byte(reg, false, false);
    if (rc == 0)
        rc = k3_i2c_write_byte(val, false, true);
    if (rc != 0)
        k3_i2c_reset();
    return rc;
}

/* 读一个 8 位寄存器：reset → addr+W → reg → addr+R(START) → 读 1 字节(NAK+STOP) */
static int k3_i2c_read_reg(uint8_t addr, uint8_t reg, uint8_t *out)
{
    int rc;

    k3_i2c_reset();
    rc = k3_i2c_write_byte((uint8_t)(addr << 1), true, false);
    if (rc == 0)
        rc = k3_i2c_write_byte(reg, false, false);
    if (rc == 0)
        rc = k3_i2c_write_byte((uint8_t)((addr << 1) | 1U), true, false);
    if (rc == 0)
        rc = k3_i2c_read_byte(out, false, true, true);
    k3_i2c_reset();
    return rc;
}

void platform_board_init(void)
{
    uintptr_t pinctrl = device_mmio(K3_PINCTRL_BASE);
    uintptr_t apbc = device_mmio(K3_APBC_BASE);
    uintptr_t mpmu = device_mmio(K3_MPMU_BASE);
    uint8_t cfg = 0, pwm = 0;
    uint32_t v;
    int rc;

    g_k3_i2c6 = device_mmio(K3_I2C6_BASE);

    /* GPIO1 IO 电源域 = 3.3V（APBC ASAR 解锁后只允许一次访问） */
    write32(0xBABA, (volatile void *)(apbc + 0x50));
    write32(0xEB10, (volatile void *)(apbc + 0x54));
    write32(0, (volatile void *)(pinctrl + 0x800 + 0x04));

    /* pin7 = SCL、pin8 = SDA，function 6；0xD00E 取自 vendor Linux 的 pad 值 */
    write32(0xD00E, (volatile void *)(pinctrl + (7U << 2)));
    write32(0xD00E, (volatile void *)(pinctrl + (8U << 2)));

    /* APBC TWSI6：bit0/1 时钟，bit2 复位（做一次复位脉冲） */
    v = read32((const volatile void *)(apbc + 0x60));
    write32(v | 0x3U, (volatile void *)(apbc + 0x60));
    write32(v | (1U << 2), (volatile void *)(apbc + 0x60));
    k3_delay_us(10);
    write32(v & ~(1U << 2), (volatile void *)(apbc + 0x60));
    k3_delay_us(10);

    /* 功能时钟父时钟：pll1_d78_31p5 由 MPMU_ACGR bit6 门控 */
    v = read32((const volatile void *)(mpmu + 0x1024));
    write32(v | (1U << 6) | (1U << 7), (volatile void *)(mpmu + 0x1024));

    /* 手动模式 + 静音占空比 */
    rc = k3_i2c_write_reg(K3_FAN_ADDR, K3_FAN_REG_CFG, K3_FAN_CFG_MANUAL);
    if (rc == 0)
        rc = k3_i2c_write_reg(K3_FAN_ADDR, K3_FAN_REG_PWM, K3_FAN_PWM_DUTY);

    if (rc != 0) {
        KLOG_WARN("[fan] CTF2301 init failed rc=%d (fan may stay at full speed)\n", rc);
        return;
    }

    /* 读回确认 */
    {
        int r1 = k3_i2c_read_reg(K3_FAN_ADDR, K3_FAN_REG_CFG, &cfg);
        int r2 = k3_i2c_read_reg(K3_FAN_ADDR, K3_FAN_REG_PWM, &pwm);

        if (r1 == 0 && r2 == 0 && cfg == K3_FAN_CFG_MANUAL && pwm == K3_FAN_PWM_DUTY)
            KLOG_INFO("[fan] CTF2301 @ I2C6: manual PWM=%u (quiet)\n", (unsigned)pwm);
        else
            KLOG_WARN("[fan] CTF2301 readback mismatch cfg=0x%02x pwm=0x%02x (rc=%d/%d)\n", (unsigned)cfg,
                      (unsigned)pwm, r1, r2);
    }
}
