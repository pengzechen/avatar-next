/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   driver/eth/r8169.c — RK3588 板载 RTL8125 (PCIe) 轮询网卡驱动

   硬件路径：
     U-Boot `pci enum` 初始化 RK3588 PCIe 控制器，把 RTL8125 的 I/O BAR
     映射到 CPU 物理地址 0xf3100000（已实测可做 8/16/32-bit 访问），
     内核直接在这个窗口上跑 8169/8125 寄存器。
     网卡 MMIO 的 64-bit memory BAR 在 0x9c0100000，但内核早期页表只映射
     0xC0000000-0xFFFFFFFF；用 I/O BAR 避免改页表。

   DMA：
     描述符和帧缓冲放在 0xEC000000。内核早期页表把 0xC0000000-0xFFFFFFFF
     整段映射成 Device 内存（非 cacheable），而 PMM 的 RAM 只到 0xC0000000，
     所以 0xEC000000 这块是“不在 PMM 里、CPU 以 Device 属性访问”的 RAM：
     NIC 的 DMA 和 CPU 读写天然一致，不需要 cache clean/invalidate。
     U-Boot 的 rtl8169 网卡栈也用这一带的物理地址做 DMA，说明 PCIe inbound
     窗口覆盖 0xEC000000；驱动把 CPU 物理地址直接写进描述符（identity DMA）。

   中断：
     纯轮询（net-poll 任务），不注册 GIC/PCIe INTx。RX 256 / TX 16 个
     描述符；DMA 区是 Device 内存，描述符不存在 cache 别名问题。
     TX 不再等当前描述符完成（只有环满才等最老的），否则 lwIP 在
     net-poll 里发一个 ACK 就会卡住 RX 回收，16 个 RX 描述符立刻溢出。

   参考：
     - testos-reflector RTL8169 分支（U-Boot rtl8169.c 的裸机移植）
     - Linux drivers/net/ethernet/realtek/r8169_main.c
*/

#include "types.h"
#include "mmio.h"
#include "klog.h"
#include "string.h"
#include "platform/platform_cfg.h"
#include "driver/driver.h"
#include "driver/time.h"
#include "mm/mm_vm.h"
#include "net/netdev.h"

/* ── 寄存器（RTL8125 的 8169 兼容窗口）────────────────────────────── */
#define RTL_MAC0       0x00
#define RTL_MAR0       0x08
#define RTL_TXDESC_LO  0x20
#define RTL_TXDESC_HI  0x24
#define RTL_CHIPCMD    0x37
#define RTL_TXPOLL_8125 0x90
#define RTL_INTRMASK_8125 0x38
#define RTL_INTRSTATUS_8125 0x3C
#define RTL_TXCONFIG   0x40
#define RTL_RXCONFIG   0x44
#define RTL_RXMISSED   0x4C
#define RTL_CFG9346    0x50
#define RTL_PHYAR      0x60
#define RTL_PHYSTATUS  0x6C
#define RTL_RXMAXSIZE  0xDA
#define RTL_CPLUSCMD   0xE0
#define RTL_RXDESC_LO  0xE4
#define RTL_RXDESC_HI  0xE8
#define RTL_EARLYTXTHRES 0xEC
#define RTL_FUNCEVENT  0xF0
#define RTL_MULTIINTR  0x5C

#define RTL_CMD_RESET  0x10
#define RTL_CMD_RXENB  0x08
#define RTL_CMD_TXENB  0x04
#define RTL_CFG_UNLOCK 0xC0

#define RTL_RXCONFIG_MASK 0xFF7E1880U
#define RTL_RX_FIFO_THRESH 7U
#define RTL_RX_DMA_BURST   6U
#define RTL_TX_DMA_BURST   6U
#define RTL_INTERFRAME_GAP 3U
#define RTL_RX_PACKET_MAX  0x0800U /* 16K-1? U-Boot 用 0x0800，保持 */
#define RTL_EARLY_TX_THRES 0x3FU
#define RTL_RXDV_GATED_EN  0x00080000U

#define RTL_PHY_CTRL_REG      0
#define RTL_PHY_STAT_REG      1
#define RTL_PHY_AUTO_NEGO_REG 4
#define RTL_PHY_1000_CTRL_REG 9
#define RTL_PHY_RESTART_ANEG  0x0200
#define RTL_PHY_ENABLE_ANEG   0x1000
#define RTL_PHY_ANEG_COMPLETE 0x0020
#define RTL_PHY_CAP_10H       0x0020
#define RTL_PHY_CAP_10F       0x0040
#define RTL_PHY_CAP_100H      0x0080
#define RTL_PHY_CAP_100F      0x0100
#define RTL_PHY_CAP_1000F     0x0200

#define RTL_PHYSTATUS_LINK  0x02
#define RTL_PHYSTATUS_1000  0x10
#define RTL_PHYSTATUS_100   0x08
#define RTL_PHYSTATUS_FULL  0x01

#define RTL_DESC_OWN 0x80000000U
#define RTL_DESC_EOR 0x40000000U
#define RTL_DESC_FS  0x20000000U
#define RTL_DESC_LS  0x10000000U
#define RTL_DESC_RX_ERR 0x00200000U

#define RTL_RX_BUF_SIZE 2048U
#define RTL_TX_BUF_SIZE 2048U
/* RX 256 * 2048 = 512 KiB，足够吸收 100 Mbps 的突发；TX 16 个环
   让 ACK 发送不再阻塞 net-poll 的 RX 回收。 */
#define RTL_RX_DESC     256U
#define RTL_TX_DESC     16U
#define RTL_FRAME_MAX   1514U
#define RTL_ETH_ZLEN    60U

/*
   DMA 区：platform.conf 的 reserves 里保留 0xEC000000-0xEC0FFFFF。
   布局（RTL8169 要求描述符环基址 256 字节对齐）：
     0x0000  TX 描述符环（16 * 16 B，256 B 对齐）
     0x0100  RX 描述符环（256 * 16 B = 4 KiB）
     0x2000  TX 缓冲（16 * 2048 = 32 KiB）
     0xA000  RX 缓冲（256 * 2048 = 512 KiB）
   总占用 0x8A000 < 1 MiB。
*/
#define RTL_DMA_PHYS 0xEC000000UL
#define RTL_DMA_SIZE 0x00100000UL

struct rtl_desc {
    uint32_t status;
    uint32_t vlan;
    uint32_t addr;
    uint32_t addr_hi;
};

static struct {
    uintptr_t base;
    uint8_t mac[6];
    struct rtl_desc *tx_desc;
    struct rtl_desc *rx_desc;
    uint8_t *tx_buf;
    uint8_t *rx_buf;
    uint32_t rx_cur;
    uint32_t tx_cur;
    uint32_t tx_dirty;
    uint32_t tx_used;
    uint32_t rx_errs;
    bool up;
} g_rtl;

static inline uint8_t rtl_rd8(uint32_t off)
{
    return read8((const volatile void *)(g_rtl.base + off));
}
static inline uint16_t rtl_rd16(uint32_t off)
{
    return read16((const volatile void *)(g_rtl.base + off));
}
static inline uint32_t rtl_rd32(uint32_t off)
{
    return read32((const volatile void *)(g_rtl.base + off));
}
static inline void rtl_wr8(uint32_t off, uint8_t v)
{
    write8(v, (volatile void *)(g_rtl.base + off));
}
static inline void rtl_wr16(uint32_t off, uint16_t v)
{
    write16(v, (volatile void *)(g_rtl.base + off));
}
static inline void rtl_wr32(uint32_t off, uint32_t v)
{
    write32(v, (volatile void *)(g_rtl.base + off));
}

static void rtl_mdio_write(uint32_t reg, uint16_t val)
{
    rtl_wr32(RTL_PHYAR, 0x80000000U | ((reg & 0xFFU) << 16) | val);
    for (int i = 0; i < 1000; i++) {
        if (!(rtl_rd32(RTL_PHYAR) & 0x80000000U))
            return;
        timer_delay_us(10);
    }
    KLOG_WARN("[r8169] MDIO write reg %u timeout\n", reg);
}

static int rtl_mdio_read(uint32_t reg)
{
    rtl_wr32(RTL_PHYAR, (reg & 0xFFU) << 16);
    for (int i = 0; i < 1000; i++) {
        uint32_t v = rtl_rd32(RTL_PHYAR);
        if (v & 0x80000000U)
            return (int)(v & 0xFFFFU);
        timer_delay_us(10);
    }
    KLOG_WARN("[r8169] MDIO read reg %u timeout\n", reg);
    return -1;
}

static void rtl_chip_reset(void)
{
    rtl_wr8(RTL_CHIPCMD, RTL_CMD_RESET);
    for (int i = 0; i < 1000; i++) {
        if (!(rtl_rd8(RTL_CHIPCMD) & RTL_CMD_RESET))
            return;
        timer_delay_us(10);
    }
    KLOG_WARN("[r8169] chip reset timeout\n");
}

static void rtl_phy_init(void)
{
    int adv = rtl_mdio_read(RTL_PHY_AUTO_NEGO_REG);
    if (adv < 0)
        return;

    /* 10/100/1000 full/half，保留低 5 位 */
    rtl_mdio_write(RTL_PHY_AUTO_NEGO_REG,
                   RTL_PHY_CAP_10H | RTL_PHY_CAP_10F | RTL_PHY_CAP_100H | RTL_PHY_CAP_100F |
                       ((uint32_t)adv & 0x1FU));
    rtl_mdio_write(RTL_PHY_1000_CTRL_REG, RTL_PHY_CAP_1000F);
    rtl_mdio_write(RTL_PHY_CTRL_REG, RTL_PHY_ENABLE_ANEG | RTL_PHY_RESTART_ANEG);

    for (int i = 0; i < 200; i++) {
        int st = rtl_mdio_read(RTL_PHY_STAT_REG);
        if (st > 0 && (st & RTL_PHY_ANEG_COMPLETE))
            break;
        timer_delay_ms(10);
    }

    uint8_t ps = rtl_rd8(RTL_PHYSTATUS);
    if (ps & RTL_PHYSTATUS_LINK) {
        const char *speed = (ps & RTL_PHYSTATUS_1000) ? "1000" : ((ps & RTL_PHYSTATUS_100) ? "100" : "10");
        KLOG_INFO("[r8169] link up, %s Mbps %s-duplex\n", speed, (ps & RTL_PHYSTATUS_FULL) ? "full" : "half");
    } else {
        KLOG_WARN("[r8169] PHY autoneg complete but link is down\n");
    }
}

static void rtl_setup_desc(void)
{
    uint8_t *dma = (uint8_t *)phys_to_virt(RTL_DMA_PHYS);
    memset(dma, 0, RTL_DMA_SIZE);

    g_rtl.tx_desc = (struct rtl_desc *)(dma + 0x0000);
    g_rtl.rx_desc = (struct rtl_desc *)(dma + 0x0100);
    g_rtl.tx_buf = dma + 0x2000;
    g_rtl.rx_buf = dma + 0xA000;
    g_rtl.rx_cur = 0;
    g_rtl.tx_cur = 0;
    g_rtl.tx_dirty = 0;
    g_rtl.tx_used = 0;
    g_rtl.rx_errs = 0;

    for (uint32_t i = 0; i < RTL_TX_DESC; i++) {
        g_rtl.tx_desc[i].status = 0;
        g_rtl.tx_desc[i].addr = RTL_DMA_PHYS + 0x2000 + i * RTL_TX_BUF_SIZE;
        g_rtl.tx_desc[i].addr_hi = 0;
    }

    for (uint32_t i = 0; i < RTL_RX_DESC; i++) {
        g_rtl.rx_desc[i].status = RTL_DESC_OWN | RTL_RX_BUF_SIZE |
                                  ((i == RTL_RX_DESC - 1) ? RTL_DESC_EOR : 0);
        g_rtl.rx_desc[i].addr = RTL_DMA_PHYS + 0xA000 + i * RTL_RX_BUF_SIZE;
        g_rtl.rx_desc[i].addr_hi = 0;
    }

    /* DMA 区在 0xEC000000，内核页表把 0xC0000000-0xFFFFFFFF 映射成
       Device 内存（非 cacheable），所以描述符/缓冲天然对 NIC 可见，
       不需要 cache clean/invalidate。 */
}

static void rtl_hw_start(void)
{
    rtl_wr8(RTL_CFG9346, RTL_CFG_UNLOCK);
    rtl_wr8(RTL_EARLYTXTHRES, RTL_EARLY_TX_THRES);
    rtl_wr16(RTL_RXMAXSIZE, RTL_RX_PACKET_MAX);

    uint32_t rx = (RTL_RX_FIFO_THRESH << 13) | (RTL_RX_DMA_BURST << 8) |
                  (0x08U | 0x04U | 0x02U) | /* broadcast/multicast/my phys */
                  (rtl_rd32(RTL_RXCONFIG) & RTL_RXCONFIG_MASK);
    rtl_wr32(RTL_RXCONFIG, rx);
    rtl_wr32(RTL_TXCONFIG, (RTL_TX_DMA_BURST << 8) | (RTL_INTERFRAME_GAP << 24));

    rtl_wr32(RTL_TXDESC_LO, (uint32_t)(RTL_DMA_PHYS + 0x0000));
    rtl_wr32(RTL_TXDESC_HI, 0);
    rtl_wr32(RTL_RXDESC_LO, (uint32_t)(RTL_DMA_PHYS + 0x0100));
    rtl_wr32(RTL_RXDESC_HI, 0);

    /* 描述符基址写好后再使能 TX/RX */
    rtl_wr8(RTL_CHIPCMD, RTL_CMD_TXENB | RTL_CMD_RXENB);

    rtl_wr32(RTL_MAR0, 0xFFFFFFFFU);
    rtl_wr32(RTL_MAR0 + 4, 0xFFFFFFFFU);
    rtl_wr16(RTL_INTRMASK_8125, 0);
    rtl_wr16(RTL_INTRSTATUS_8125, 0xFFFF);
    rtl_wr16(RTL_MULTIINTR, rtl_rd16(RTL_MULTIINTR) & 0xF000U);
    rtl_wr32(RTL_RXMISSED, 0);

    /* 内核/U-Boot 可能留下 RxDv_Gated_En，清掉 */
    uint32_t fe = rtl_rd32(RTL_FUNCEVENT);
    fe &= ~RTL_RXDV_GATED_EN;
    rtl_wr32(RTL_FUNCEVENT, fe);

    rtl_wr8(RTL_CFG9346, 0);
    timer_delay_us(10);
}

static int rtl_netdev_send(void *ctx, const uint8_t *frame, size_t len)
{
    (void)ctx;
    if (!g_rtl.up || !frame || len == 0 || len > RTL_FRAME_MAX)
        return -1;

    /*
       TX 环：只有 16 个描述符都还被 NIC 持有时才等最老的一个。
       旧实现是单描述符 + 每次等它完成；net-poll 在 lwIP 发 ACK 时
       被这个等待卡住，期间的 RX 全部堆在 16 个描述符里溢出。
    */
    /* 回收已经完成的描述符（硬件按序完成）。 */
    while (g_rtl.tx_used > 0 && !(g_rtl.tx_desc[g_rtl.tx_dirty].status & RTL_DESC_OWN)) {
        g_rtl.tx_dirty = (g_rtl.tx_dirty + 1U) % RTL_TX_DESC;
        g_rtl.tx_used--;
    }

    if (g_rtl.tx_used == RTL_TX_DESC) {
        uint64_t deadline = timer_get_uptime_ms() + 10;
        while ((g_rtl.tx_desc[g_rtl.tx_dirty].status & RTL_DESC_OWN) &&
               timer_get_uptime_ms() < deadline)
            timer_delay_us(20);
        if (g_rtl.tx_desc[g_rtl.tx_dirty].status & RTL_DESC_OWN) {
            KLOG_WARN("[r8169] tx ring full, status=0x%08x\n", g_rtl.tx_desc[g_rtl.tx_dirty].status);
            return -1;
        }
        g_rtl.tx_dirty = (g_rtl.tx_dirty + 1U) % RTL_TX_DESC;
        g_rtl.tx_used--;
    }

    uint32_t idx = g_rtl.tx_cur;
    uint8_t *buf = g_rtl.tx_buf + idx * RTL_TX_BUF_SIZE;
    uint32_t n = (uint32_t)len;
    memcpy(buf, frame, n);
    while (n < RTL_ETH_ZLEN)
        buf[n++] = 0;

    struct rtl_desc *d = &g_rtl.tx_desc[idx];
    d->addr = RTL_DMA_PHYS + 0x2000 + idx * RTL_TX_BUF_SIZE;
    d->addr_hi = 0;
    d->status = RTL_DESC_OWN | RTL_DESC_FS | RTL_DESC_LS |
                ((idx == RTL_TX_DESC - 1) ? RTL_DESC_EOR : 0) | n;

    rtl_wr8(RTL_TXPOLL_8125, 0x01);
    g_rtl.tx_cur = (g_rtl.tx_cur + 1U) % RTL_TX_DESC;
    g_rtl.tx_used++;
    return 0;
}

static int rtl_netdev_recv(void *ctx, uint8_t *frame, size_t maxlen)
{
    (void)ctx;
    if (!g_rtl.up || !frame)
        return -1;

    uint32_t st = g_rtl.rx_desc[g_rtl.rx_cur].status;
    if (st & RTL_DESC_OWN)
        return 0;

    int len = 0;
    if (!(st & RTL_DESC_RX_ERR))
        len = (int)(st & 0x1FFFU) - 4; /* 去掉 FCS */

    if (len > 0 && (size_t)len <= maxlen && len <= (int)RTL_RX_BUF_SIZE) {
        memcpy(frame, g_rtl.rx_buf + g_rtl.rx_cur * RTL_RX_BUF_SIZE, (size_t)len);
    } else {
        if (st & RTL_DESC_RX_ERR)
            KLOG_WARN("[r8169] rx error status=0x%08x\n", st);
        else if (len > 0)
            KLOG_WARN("[r8169] rx bad length %d status=0x%08x\n", len, st);
        len = 0;
    }

    struct rtl_desc *d = &g_rtl.rx_desc[g_rtl.rx_cur];
    d->addr = RTL_DMA_PHYS + 0xA000 + g_rtl.rx_cur * RTL_RX_BUF_SIZE;
    d->addr_hi = 0;
    d->status = RTL_DESC_OWN | RTL_RX_BUF_SIZE |
                ((g_rtl.rx_cur == RTL_RX_DESC - 1) ? RTL_DESC_EOR : 0);
    g_rtl.rx_cur = (g_rtl.rx_cur + 1) % RTL_RX_DESC;

    /* 轮询 IntrStatus，清 RxFIFOOver/RxOverflow，避免单条错误把 RX 停住 */
    uint16_t is = rtl_rd16(RTL_INTRSTATUS_8125);
    if (is & 0x0052U) { /* RxFIFOOver | RxOverflow | RxErr */
        g_rtl.rx_errs++;
        /* 不要在收包热路径每包打一行：1.5 Mbaud 串口一行 ~0.5 ms，
           日志本身会把 net-poll 卡住，越打越溢出。 */
        if (g_rtl.rx_errs <= 3U || (g_rtl.rx_errs & 0x3FFU) == 0U)
            KLOG_WARN("[r8169] rx status=0x%04x (overflow/error), total=%u\n", is, g_rtl.rx_errs);
        rtl_wr16(RTL_INTRSTATUS_8125, is);
    }

    return len;
}

static netdev_t g_rtl_netdev = {
    .name = "rtl8125",
    .ctx = NULL,
    .send = rtl_netdev_send,
    .recv = rtl_netdev_recv,
    .recv_into = rtl_netdev_recv,
};

static int rtl_probe(const device_t *dev)
{
    (void)dev;

    g_rtl.base = platform_get_mmio("eth", "base");
    if (!g_rtl.base) {
        KLOG_ERROR("[r8169] platform.eth.base not configured\n");
        return -1;
    }

    /* U-Boot `pci enum` 必须已经把 I/O BAR 映射到 0xf3100000 */
    for (int i = 0; i < 6; i++)
        g_rtl.mac[i] = rtl_rd8(RTL_MAC0 + (uint32_t)i);

    KLOG_INFO("[r8169] base=0x%lx mac=%02x:%02x:%02x:%02x:%02x:%02x\n", (unsigned long)g_rtl.base, g_rtl.mac[0],
              g_rtl.mac[1], g_rtl.mac[2], g_rtl.mac[3], g_rtl.mac[4], g_rtl.mac[5]);

    if (g_rtl.mac[0] == 0 && g_rtl.mac[1] == 0 && g_rtl.mac[2] == 0) {
        KLOG_ERROR("[r8169] MAC reads as zero; PCIe BAR not mapped? (run `pci enum` in boot.scr)\n");
        return -1;
    }

    rtl_chip_reset();
    rtl_phy_init();
    rtl_setup_desc();
    rtl_hw_start();

    g_rtl.up = true;
    memcpy(g_rtl_netdev.mac, g_rtl.mac, 6);
    return netdev_register(&g_rtl_netdev);
}

DRIVER_ENTRY(driver_r8169) = {
    .name = "r8169",
    .cls = DRV_NET,
    .phase = DRV_PHASE_NET,
    .start_phase = DRV_PHASE_COUNT,
    .probe = rtl_probe,
};
