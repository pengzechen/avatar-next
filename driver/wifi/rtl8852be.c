/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   driver/wifi/rtl8852be.c — Realtek RTL8852BE (PCIe WiFi 6) 驱动

   当前只实现 M0：可见性探测。
   目标是在不下载固件、不碰 RF 的前提下，回答三个上板前无法确定的问题：

     1. U-Boot 的 `pci enum` 到底有没有把 pcie2x1l0 枚举出来（link 在 L0）；
     2. 8852BE 的 PCI ID 是否是 10ec:b852 之后预期的那个；
     3. BAR0 被 U-Boot 分到哪个地址、是 32 位还是 64 位窗口。

   为什么能直接读 config space：
     RK3588 的 DWC PCIe 控制器把 config 访问做成 "iATU 把目标设备的
     config space 映射到 ECAM 窗口"。U-Boot 枚举完以后 iATU 仍指向
     bus 0x20 / dev 0 / fn 0（这条总线上只有 WiFi 一个设备），
     所以内核在 0xf2000000 + reg 上读到的就是 8852BE 的配置空间。
     如果 M0 读到 0xffffffff，说明 iATU 没有指向设备（或 l0 没上电），
     那时才需要 M0b：动态映射 DBI（0xa_40800000）+ 自己编程 iATU。

   MMIO 访问约定：
     platform.conf 里 mmio_vma = true，所有物理地址经 device_mmio()
     加 KERNEL_VMA；0xC0000000-0xFFFFFFFF 已经被早期页表映射成
     Device memory（非 cacheable），所以这里不需要额外映射。

   参考：
     - docs/wifi/RTL8852BE.md
     - mainline rtw89: drivers/net/wireless/realtek/rtw89/rtw8852be.c
     - RK3588 pcie2x1l0: APB 0xfe170000, config 0xf2000000, bus 0x20
*/

#include "types.h"
#include "mmio.h"
#include "klog.h"
#include "driver/driver.h"
#include "driver/wifi.h"
#include "driver/time.h"
#include "fs/fs_read.h"
#include "net/wifi_netif.h"
#include "string.h"
#include <stdarg.h>

/* ── PCI 配置空间 ─────────────────────────────────────────────────── */
#define PCI_CFG_VENDOR_ID   0x00U
#define PCI_CFG_DEVICE_ID   0x02U
#define PCI_CFG_COMMAND     0x04U
#define PCI_CFG_STATUS      0x06U
#define PCI_CFG_REVISION    0x08U
#define PCI_CFG_CLASS       0x0BU /* base class；subclass=0x0A, prog-if=0x09 */
#define PCI_CFG_HEADER_TYPE 0x0EU
#define PCI_CFG_BAR0        0x10U
#define PCI_CFG_CAP_PTR     0x34U

#define PCI_CMD_MEM_SPACE   0x0002U
#define PCI_CMD_BUS_MASTER  0x0004U
#define PCI_STATUS_CAP_LIST 0x0010U

#define PCI_CAP_ID_PM   0x01U
#define PCI_CAP_ID_MSI  0x05U
#define PCI_CAP_ID_PCIE 0x10U
#define PCI_CAP_ID_MSIX 0x11U

#define PCI_VENDOR_ID_REALTEK  0x10ECU
#define PCI_DEVICE_ID_8852BE   0xB852U
#define PCI_DEVICE_ID_8852BE_2 0xB85BU

/* ── RK3588 PCIe2x1l0 APB（vendor 寄存器，不是 DBI/ATU）──────────── */
#define RK_PCIE_APB_LTSSM_STATUS 0x300U
#define RK_PCIE_LTSSM_LINKUP     (0x3U << 16) /* SMLH_LINKUP | RDLH_LINKUP */
#define RK_PCIE_LTSSM_L0         0x11U        /* SMLH/RDLH 低 6 位 */

/*
   RK3588 pcie2x1l0 的 DBI / iATU。

   DBI 在 0xa_40800000（41 GiB），不在 0-4 GiB 恒等映射里；
   vm_early.c 已经把 0xa_40000000 起 1 GiB 映成 Device memory。
   DWC v4.80+ 的 iATU 是 unrolled 的：region N 的寄存器在
   ATU_BASE + N*0x200，ATU_BASE = DBI + 0x300000。
*/
#define RK_PCIE_L0_DBI_PA   0xA40800000ULL
#define RK_PCIE_DBI_ATU_OFF 0x00300000U
#define RK_PCIE_L0_CFG_BASE 0xF2000000U
#define RK_PCIE_L0_CFG_SIZE 0x00100000U

/*
   pcie2x1l0 的 mem32 窗口起点。BAR2 会被 U-Boot 的 pciauto 分到
   0x40100000（内核 RAM 里！），驱动必须把它改到这块窗口。
*/
#define RTL8852BE_MMIO_PA 0xF2200000U
#define RTL8852BE_BAR_IDX 2U

#define DWC_ATU_CTRL1        0x000U
#define DWC_ATU_CTRL2        0x004U
#define DWC_ATU_LOWER_BASE   0x008U
#define DWC_ATU_UPPER_BASE   0x00CU
#define DWC_ATU_LIMIT        0x010U
#define DWC_ATU_LOWER_TARGET 0x014U
#define DWC_ATU_UPPER_TARGET 0x018U
#define DWC_ATU_ENABLE       0x80000000U
#define DWC_ATU_TYPE_CFG0    0x4U

/* ── 8852BE BAR0 里的寄存器（来自 rtw89 reg.h，只用于 M0 存活检查）── */
#define R_AX_SYS_ISO_CTRL        0x0000U
#define R_AX_SYS_ISO_CTRL_EXTEND 0x0080U
#define R_AX_SYS_CFG1            0x00F0U

static struct {
    uintptr_t cfg; /* config/ECAM 窗口（内核虚拟地址） */
    uintptr_t apb; /* APB 寄存器块（内核虚拟地址） */
    uintptr_t dbi; /* PCIe 控制器 DBI（内核虚拟地址） */
    uintptr_t atu; /* iATU unrolled 基址（DBI + 0x300000） */
    uint32_t bus;  /* 设备所在 root bus（仅日志/校验） */

    uint16_t vendor;
    uint16_t device;
    uint8_t revision;
    uint8_t class_rev[4];
    uint8_t header_type;

    uint64_t bar[6];
    bool bar_is_io[6];

    bool cap_msi;
    bool cap_msix;
    bool cap_pm;
    bool cap_pcie;

    bool link_up;
    uint32_t ltssm;

    /* 固件头解析结果（/proc/wifi 会显示） */
    const char *fw_path;
    uint64_t fw_size;
    bool fw_mfw;
    uint32_t fw_nr;
    uint32_t fw_normal;
    uint8_t fw_ver[4];
} g_w;

static inline uint32_t wifi_cfg_rd32(uint32_t off)
{
    return read32((const volatile void *)(g_w.cfg + off));
}

static inline void wifi_cfg_wr32(uint32_t off, uint32_t val)
{
    write32(val, (volatile void *)(g_w.cfg + off));
}

static inline uint8_t wifi_cfg_rd8(uint32_t off)
{
    uint32_t v = wifi_cfg_rd32(off & ~0x3U);
    return (uint8_t)(v >> ((off & 0x3U) * 8U));
}

static inline uint16_t wifi_cfg_rd16(uint32_t off)
{
    uint32_t v = wifi_cfg_rd32(off & ~0x3U);
    return (uint16_t)(v >> ((off & 0x2U) * 8U));
}

/*
   把 iATU 的 region 0 编程成 "CPU 0xf2000000 -> 指定 (bus,dev,fn) 的
   config 空间"。完全照搬 DWC 的 dw_pcie_prog_outbound_atu(CFG0)：
     CTRL1 = type(CFG0)
     CTRL2 = ENABLE
     LOWER_BASE/LIMIT = CPU 地址窗口
     LOWER_TARGET = (bus << 24) | (dev << 19) | (fn << 16)
*/
static bool rk_pcie_atu_prog_cfg0(uintptr_t atu, uint32_t busdev)
{
    write32(0, (volatile void *)(atu + DWC_ATU_CTRL2));
    write32(RK_PCIE_L0_CFG_BASE, (volatile void *)(atu + DWC_ATU_LOWER_BASE));
    write32(0, (volatile void *)(atu + DWC_ATU_UPPER_BASE));
    write32(RK_PCIE_L0_CFG_BASE + RK_PCIE_L0_CFG_SIZE - 1U, (volatile void *)(atu + DWC_ATU_LIMIT));
    write32(busdev, (volatile void *)(atu + DWC_ATU_LOWER_TARGET));
    write32(0, (volatile void *)(atu + DWC_ATU_UPPER_TARGET));
    write32(DWC_ATU_TYPE_CFG0, (volatile void *)(atu + DWC_ATU_CTRL1));
    write32(DWC_ATU_ENABLE, (volatile void *)(atu + DWC_ATU_CTRL2));

    for (int i = 0; i < 100; i++) {
        if (read32((const volatile void *)(atu + DWC_ATU_CTRL2)) & DWC_ATU_ENABLE)
            return true;
        timer_delay_us(10);
    }
    return false;
}

static void rtl8852be_read_caps(void)
{
    uint16_t status = wifi_cfg_rd16(PCI_CFG_STATUS);
    uint8_t ptr = wifi_cfg_rd8(PCI_CFG_CAP_PTR);

    if (!(status & PCI_STATUS_CAP_LIST) || ptr == 0U)
        return;

    for (unsigned i = 0; i < 48U && ptr != 0U; i++) {
        uint8_t id = wifi_cfg_rd8(ptr);
        uint8_t next = wifi_cfg_rd8(ptr + 1U);

        switch (id) {
        case PCI_CAP_ID_PM:
            g_w.cap_pm = true;
            break;
        case PCI_CAP_ID_MSI:
            g_w.cap_msi = true;
            break;
        case PCI_CAP_ID_PCIE:
            g_w.cap_pcie = true;
            break;
        case PCI_CAP_ID_MSIX:
            g_w.cap_msix = true;
            break;
        default:
            break;
        }

        KLOG_DRIVER("[rtl8852be] cap id=0x%02x at 0x%02x next=0x%02x\n", id, ptr, next);

        if (next == ptr)
            break; /* 环形/损坏的链 */
        ptr = next;
    }
}

static void rtl8852be_read_bars(void)
{
    for (unsigned i = 0; i < 6U; i++) {
        uint32_t off = PCI_CFG_BAR0 + i * 4U;
        uint32_t lo = wifi_cfg_rd32(off);
        bool io = (lo & 0x1U) != 0U;
        uint64_t addr = (uint64_t)(lo & ~0xFU);

        g_w.bar_is_io[i] = io;

        /*
           memory BAR 的 bit2 表示 64 位：紧接着的 4 字节是 BAR 的高 32 位，
           不是独立的 BAR。I/O BAR 永远是 32 位。
        */
        if (!io && (lo & 0x4U) != 0U && i < 5U) {
            addr |= (uint64_t)wifi_cfg_rd32(off + 4U) << 32;
            g_w.bar[i] = addr;
            i++;
            g_w.bar[i] = 0;
            g_w.bar_is_io[i] = false;
            KLOG_DRIVER("[rtl8852be] BAR%u mem64 addr=0x%llx raw=0x%08x (high half skipped)\n", i - 1,
                        (unsigned long long)addr, lo);
            continue;
        }

        g_w.bar[i] = addr;
        KLOG_DRIVER("[rtl8852be] BAR%u %s addr=0x%llx raw=0x%08x\n", i, io ? "io" : "mem", (unsigned long long)addr,
                    lo);
    }

    if (g_w.bar_is_io[0] || g_w.bar[0] == 0U) {
        KLOG_WARN("\n[rtl8852be] BAR0 is %s (addr=0x%llx); 8852BE expects a memory BAR0\n",
                  g_w.bar_is_io[0] ? "I/O" : "empty", (unsigned long long)g_w.bar[0]);
    }
}

static void rtl8852be_check_link(void)
{
    g_w.ltssm = read32((const volatile void *)(g_w.apb + RK_PCIE_APB_LTSSM_STATUS));
    g_w.link_up =
        ((g_w.ltssm & RK_PCIE_LTSSM_LINKUP) == RK_PCIE_LTSSM_LINKUP) && ((g_w.ltssm & 0x3FU) == RK_PCIE_LTSSM_L0);
}

/*
   在 0..0x3f 上扫 config。先试 platform.conf 给的 bus（省时间），
   再全扫。U-Boot 的 bus 编号和 DT bus-range 无关，实测 8852BE 在 bus 6。
*/
static bool rtl8852be_find(uint32_t preferred)
{
    for (unsigned pass = 0; pass < 2U; pass++) {
        for (uint32_t b = 0; b < 0x40U; b++) {
            if (pass == 0U && b != preferred)
                continue;
            if (pass == 1U && b == preferred)
                continue;

            if (!rk_pcie_atu_prog_cfg0(g_w.atu, b << 24))
                return false;

            uint32_t id = wifi_cfg_rd32(PCI_CFG_VENDOR_ID);
            uint16_t dev = (uint16_t)(id >> 16);

            if ((uint16_t)id == PCI_VENDOR_ID_REALTEK &&
                (dev == PCI_DEVICE_ID_8852BE || dev == PCI_DEVICE_ID_8852BE_2)) {
                g_w.bus = b;
                g_w.vendor = PCI_VENDOR_ID_REALTEK;
                g_w.device = dev;
                if (b != preferred)
                    KLOG_WARN("[rtl8852be] found on bus 0x%x (platform.conf says 0x%x)\n", b, preferred);
                return true;
            }
        }
    }
    return false;
}

/*
   把 8852BE 的 memory BAR（BAR2，64-bit，1 MiB）改到 mem32 窗口，
   然后打开 memory decode + bus master。
*/
static bool rtl8852be_setup_mmio_bar(void)
{
    if (g_w.bar_is_io[RTL8852BE_BAR_IDX] || g_w.bar[RTL8852BE_BAR_IDX] == 0U) {
        KLOG_ERROR("[rtl8852be] BAR%u is not a memory BAR\n", RTL8852BE_BAR_IDX);
        return false;
    }

    uint32_t off = PCI_CFG_BAR0 + RTL8852BE_BAR_IDX * 4U;
    uint32_t old_lo = wifi_cfg_rd32(off);
    uint32_t old_hi = wifi_cfg_rd32(off + 4U);

    /* 先关 memory decode，再改 BAR，避免改到一半的地址被设备解码 */
    uint16_t cmd = wifi_cfg_rd16(PCI_CFG_COMMAND);
    wifi_cfg_wr32(PCI_CFG_COMMAND, (uint32_t)(cmd & ~PCI_CMD_MEM_SPACE));

    wifi_cfg_wr32(off, RTL8852BE_MMIO_PA);
    wifi_cfg_wr32(off + 4U, 0);

    /* 打开 memory decode + bus master */
    wifi_cfg_wr32(PCI_CFG_COMMAND, (uint32_t)(cmd | PCI_CMD_MEM_SPACE | PCI_CMD_BUS_MASTER));

    uint32_t new_lo = wifi_cfg_rd32(off);
    uint32_t new_hi = wifi_cfg_rd32(off + 4U);
    uint16_t new_cmd = wifi_cfg_rd16(PCI_CFG_COMMAND);

    KLOG_DRIVER("[rtl8852be] BAR%u 0x%08x%08x -> 0x%08x%08x cmd=0x%04x\n", RTL8852BE_BAR_IDX, old_hi, old_lo, new_hi,
                new_lo, new_cmd);

    if ((new_lo & ~0xFULL) != RTL8852BE_MMIO_PA || new_hi != 0U) {
        KLOG_ERROR("[rtl8852be] BAR write did not stick (0x%08x%08x)\n", new_hi, new_lo);
        return false;
    }
    return true;
}

/* 在重定位后的 memory BAR 上读几个已知寄存器，确认设备在响应。 */
static void rtl8852be_check_mmio(void)
{
    uintptr_t bar = device_mmio(RTL8852BE_MMIO_PA);

    uint32_t iso = read32((const volatile void *)(bar + R_AX_SYS_ISO_CTRL));
    uint32_t ext = read32((const volatile void *)(bar + R_AX_SYS_ISO_CTRL_EXTEND));
    uint32_t cfg1 = read32((const volatile void *)(bar + R_AX_SYS_CFG1));

    KLOG_DRIVER("[rtl8852be] mmio[0x%04x]=0x%08x [0x%04x]=0x%08x [0x%04x]=0x%08x\n", R_AX_SYS_ISO_CTRL, iso,
                R_AX_SYS_ISO_CTRL_EXTEND, ext, R_AX_SYS_CFG1, cfg1);

    if (iso == 0xFFFFFFFFU && cfg1 == 0xFFFFFFFFU)
        KLOG_WARN("[rtl8852be] memory BAR reads all-ones; device not decoding MMIO?\n");
}

/* ── 固件头解析（M1 第一步）────────────────────────────────────────
   rtw89 的固件有两种格式：
     - legacy：文件开头就是 32 字节 fw header（sig != 0xff）
     - MFW：开头 16 字节 mfw header（sig == 0xff），后面跟 fw_nr 个
       16 字节 image info，每个 info 指向一个 legacy fw header。
   firmware 的 type 必须和驱动的 enum rtw89_fw_type 对齐：
   RTW89_FW_NORMAL = 1。2026 年的 linux-firmware 把 normal 改成了
   type=5，6.2.15 驱动选不中；要用 2023-02 那版（type=1）。
*/
#define FW_HDR_SIZE 32U
#define FW_MFW_HDR_SIZE 16U
#define FW_MFW_INFO_SIZE 16U
#define FW_TYPE_NORMAL 1U

struct fw_mfw_hdr {
    uint8_t sig;
    uint8_t fw_nr;
    uint8_t rsvd0[2];
    uint8_t major, minor, sub, idx;
    uint8_t rsvd1[8];
} PACKED;

struct fw_mfw_info {
    uint8_t cv;
    uint8_t type;
    uint8_t mp;
    uint8_t rsvd;
    uint32_t shift;
    uint32_t size;
    uint8_t rsvd2[4];
} PACKED;

static uint8_t g_fw_hdr_buf[4096];

static uint32_t fw_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void rtl8852be_fw_probe(void)
{
    static const char *paths[] = {
        "/lib/firmware/rtw89/rtw8852b_fw.bin",
        "/lib/firmware/rtw89/rtw8852b_fw-1.bin",
    };
    const char *path = NULL;
    uint64_t fsize = 0;
    int n = -1;

    for (unsigned i = 0; i < ARRAY_SIZE(paths); i++) {
        n = fs_read_file_head(paths[i], g_fw_hdr_buf, sizeof(g_fw_hdr_buf), &fsize);
        if (n >= (int)FW_HDR_SIZE) {
            path = paths[i];
            break;
        }
    }

    if (!path) {
        KLOG_WARN("[rtl8852be] fw: no readable rtw8852b_fw.bin under /lib/firmware/rtw89\n");
        return;
    }

    const uint8_t *buf = g_fw_hdr_buf;

    if (buf[0] != 0xFFU) {
        /* legacy：header 直接在文件开头 */
        uint32_t w1 = fw_le32(buf + 4);
        uint32_t w3 = fw_le32(buf + 12);
        uint32_t w6 = fw_le32(buf + 24);
        g_w.fw_path = path;
        g_w.fw_size = fsize;
        g_w.fw_mfw = false;
        g_w.fw_nr = 0;
        g_w.fw_normal = 1;
        g_w.fw_ver[0] = (uint8_t)(w1 & 0xFFU);
        g_w.fw_ver[1] = (uint8_t)((w1 >> 8) & 0xFFU);
        g_w.fw_ver[2] = (uint8_t)((w1 >> 16) & 0xFFU);
        g_w.fw_ver[3] = (uint8_t)((w1 >> 24) & 0xFFU);

        KLOG_INFO("[rtl8852be] fw: %s %llu B legacy ver=%u.%u.%u.%u sec=%u hdrlen=%u\n", path,
                  (unsigned long long)fsize, w1 & 0xFFU, (w1 >> 8) & 0xFFU, (w1 >> 16) & 0xFFU, (w1 >> 24) & 0xFFU,
                  (w6 >> 8) & 0xFFU, (w3 >> 16) & 0xFFU);
        return;
    }

    struct fw_mfw_hdr hdr;
    memcpy(&hdr, buf, sizeof(hdr));
    if (hdr.fw_nr == 0U || (uint32_t)FW_MFW_HDR_SIZE + (uint32_t)hdr.fw_nr * FW_MFW_INFO_SIZE > (uint32_t)n) {
        KLOG_WARN("[rtl8852be] fw: bad MFW header nr=%u\n", hdr.fw_nr);
        return;
    }

    unsigned normal = 0;
    for (unsigned i = 0; i < hdr.fw_nr; i++) {
        struct fw_mfw_info info;
        memcpy(&info, buf + FW_MFW_HDR_SIZE + i * FW_MFW_INFO_SIZE, sizeof(info));
        if (info.type == FW_TYPE_NORMAL)
            normal++;
    }

    g_w.fw_path = path;
    g_w.fw_size = fsize;
    g_w.fw_mfw = true;
    g_w.fw_nr = hdr.fw_nr;
    g_w.fw_normal = normal;
    g_w.fw_ver[0] = hdr.major;
    g_w.fw_ver[1] = hdr.minor;
    g_w.fw_ver[2] = hdr.sub;
    g_w.fw_ver[3] = hdr.idx;

    KLOG_INFO("[rtl8852be] fw: %s %llu B MFW nr=%u ver=%u.%u.%u.%u normal=%u\n", path,
              (unsigned long long)fsize, hdr.fw_nr, hdr.major, hdr.minor, hdr.sub, hdr.idx, normal);

    for (unsigned i = 0; i < hdr.fw_nr; i++) {
        struct fw_mfw_info info;
        memcpy(&info, buf + FW_MFW_HDR_SIZE + i * FW_MFW_INFO_SIZE, sizeof(info));
        if (info.type != FW_TYPE_NORMAL)
            continue;

        /* info.shift 指向该 image 的 legacy fw header */
        if ((uint64_t)info.shift + FW_HDR_SIZE > (uint64_t)n) {
            KLOG_DRIVER("[rtl8852be] fw[%u] cv=%u type=%u shift=0x%x size=%u (header not buffered)\n", i, info.cv,
                        info.type, info.shift, info.size);
            continue;
        }

        const uint8_t *img = buf + info.shift;
        uint32_t w1 = fw_le32(img + 4);
        uint32_t w3 = fw_le32(img + 12);
        uint32_t w6 = fw_le32(img + 24);
        KLOG_DRIVER("[rtl8852be] fw[%u] cv=%u type=%u shift=0x%x size=%u ver=%u.%u.%u.%u sec=%u hdrlen=%u\n",
                    i, info.cv, info.type, info.shift, info.size, w1 & 0xFFU, (w1 >> 8) & 0xFFU, (w1 >> 16) & 0xFFU,
                    (w1 >> 24) & 0xFFU, (w6 >> 8) & 0xFFU, (w3 >> 16) & 0xFFU);
    }
}

static int rtl8852be_probe(const device_t *dev)
{
    const wifi_cfg_t *cfg = dev ? (const wifi_cfg_t *)dev->cfg : NULL;

    if (!cfg || cfg->cfg_base == 0U) {
        KLOG_ERROR("[rtl8852be] platform.wifi.cfg_base not configured\n");
        return -1;
    }

    g_w.cfg = device_mmio(cfg->cfg_base);
    g_w.apb = device_mmio(cfg->apb_base);
    g_w.bus = cfg->bus;

    KLOG_DRIVER("[rtl8852be] probe: cfg=0x%lx apb=0x%lx bus=0x%x\n", (unsigned long)g_w.cfg, (unsigned long)g_w.apb,
                g_w.bus);

    rtl8852be_check_link();

    /*
       link 没到 L0 就不要再碰 config window：此时控制器可能根本没被
       U-Boot 枚举（没有卡 / 3.3V 没开 / PERST# 没释放），继续读
       0xf2000000 有可能触发 completion timeout，把整机挂在启动阶段。
       LTSSM 寄存器本身在 SoC APB 上，读它是安全的。
    */
    if (!g_w.link_up) {
        KLOG_ERROR("[rtl8852be] LTSSM not L0: 0x%08x (pcie2x1l0 未上电/未枚举? 先看 U-Boot `pci`)\n", g_w.ltssm);
        return -1;
    }

    /*
       U-Boot 枚举完以后 iATU region 0 不一定还指着 8852BE（实测读
       config 得到 0xffffffff），所以这里自己编程。DBI 访问依赖
       vm_early.c 对 0xa_40000000 的 1 GiB 设备块映射。
    */
    g_w.dbi = device_mmio((uintptr_t)RK_PCIE_L0_DBI_PA);
    g_w.atu = g_w.dbi + RK_PCIE_DBI_ATU_OFF;

    uint32_t dbi_id = read32((const volatile void *)g_w.dbi);
    uint32_t atu_pre_ctrl2 = read32((const volatile void *)(g_w.atu + DWC_ATU_CTRL2));
    uint32_t atu_pre_base = read32((const volatile void *)(g_w.atu + DWC_ATU_LOWER_BASE));
    uint32_t atu_pre_tgt = read32((const volatile void *)(g_w.atu + DWC_ATU_LOWER_TARGET));
    KLOG_DRIVER("[rtl8852be] dbi=0x%lx rc_id=0x%08x atu: ctrl2=0x%08x base=0x%08x target=0x%08x\n",
                (unsigned long)g_w.dbi, dbi_id, atu_pre_ctrl2, atu_pre_base, atu_pre_tgt);

    if (!rk_pcie_atu_prog_cfg0(g_w.atu, g_w.bus << 24)) {
        KLOG_ERROR("[rtl8852be] iATU region0 enable timeout (atu=0x%lx)\n", (unsigned long)g_w.atu);
        return -1;
    }

    /*
       扫 bus 找 8852BE：U-Boot 的 bus 编号不是 DT 的 bus-range（实测
       pcie2x1l0 上的 8852BE 在 bus 6，platform.conf 期望 0x20）。
       先试 platform.conf 的 bus，再 0..0x3f 全扫。
    */
    if (!rtl8852be_find(g_w.bus)) {
        KLOG_ERROR("[rtl8852be] 8852BE not found on any PCI bus (U-Boot `pci` 里看 10ec:b852)\n");
        return -1;
    }

    g_w.revision = wifi_cfg_rd8(PCI_CFG_REVISION);
    g_w.header_type = wifi_cfg_rd8(PCI_CFG_HEADER_TYPE);
    g_w.class_rev[0] = wifi_cfg_rd8(PCI_CFG_CLASS - 2U); /* prog-if */
    g_w.class_rev[1] = wifi_cfg_rd8(PCI_CFG_CLASS - 1U); /* subclass */
    g_w.class_rev[2] = wifi_cfg_rd8(PCI_CFG_CLASS);      /* base class */

    KLOG_DRIVER("[rtl8852be] bus=0x%x %04x:%04x rev=%02x class=%02x%02x%02x header=%02x\n", g_w.bus, g_w.vendor,
                g_w.device, g_w.revision, g_w.class_rev[2], g_w.class_rev[1], g_w.class_rev[0], g_w.header_type);

    if (g_w.header_type != 0x00U) {
        KLOG_ERROR("[rtl8852be] unexpected header type 0x%02x\n", g_w.header_type);
        return -1;
    }

    /* 读 BAR（此时 memory decode 还没开，只读 config） */
    rtl8852be_read_bars();

    /*
       U-Boot 把 BAR2 分到 0x40100000（内核 RAM 区），直接访问会和内核
       自己的 .bss/堆重叠。改到 pcie2x1l0 的 mem32 窗口 0xf2200000，
       该窗口已在内核 0xC0000000-0xFFFFFFFF 的设备映射里。
    */
    if (!rtl8852be_setup_mmio_bar()) {
        KLOG_ERROR("[rtl8852be] failed to relocate BAR%u to 0x%x\n", RTL8852BE_BAR_IDX, RTL8852BE_MMIO_PA);
        return -1;
    }

    rtl8852be_read_caps();
    rtl8852be_check_mmio();
    rtl8852be_fw_probe();

#ifdef DRIVER_WIFI_RTW89_PORT
    /* 验证上游 rtw89 的 struct/hci_ops/MMIO 路径已能在内核里跑 */
    extern void rtw89_port_smoke_test(uintptr_t mmio_va);
    rtw89_port_smoke_test(device_mmio(RTL8852BE_MMIO_PA));

    /* 走上游 rtw89_pci_probe()（core_init/chip_info_setup/资源映射） */
    extern int rtw89_port_probe(uintptr_t cfg_va, uintptr_t bar2_va);
    (void)rtw89_port_probe(g_w.cfg, device_mmio(RTL8852BE_MMIO_PA));
#endif

    /*
       一行事实。详细寄存器在 LOG=debug + LOG_MODULES=driver 下可见。
       这里刻意不写 "up"：M0 只是"看得见"，WiFi 远没有起来。
    */
    KLOG_INFO("[rtl8852be] visible: %04x:%04x bus=0x%x bar%u=0x%x link=L0 msix=%d msi=%d\n", g_w.vendor, g_w.device,
              g_w.bus, RTL8852BE_BAR_IDX, RTL8852BE_MMIO_PA, g_w.cap_msix, g_w.cap_msi);

    return 0;
}

/* /proc/wifi：串口丢字符时的可靠读出口。见 fs/pseudofs/pseudofs.c 的 wifi_read */
extern int my_vsnprintf(char *buf, int size, const char *fmt, va_list va);

static int wifi_printf(char *buf, int size, const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = my_vsnprintf(buf, size, fmt, ap);
    va_end(ap);
    return n;
}

int wifi_status_dump(char *buf, size_t len)
{
    int cap = (int)len;
    int n = 0;

    if (!buf || len == 0)
        return 0;

    n += wifi_printf(buf + n, cap - n, "pci: %04x:%04x bus=0x%x bar2=0x%x link=%u ltssm=0x%08x\n", g_w.vendor,
                     g_w.device, g_w.bus, RTL8852BE_MMIO_PA, g_w.link_up ? 1U : 0U, g_w.ltssm);

    if (g_w.fw_path) {
        n += wifi_printf(buf + n, cap - n, "fw: %s size=%llu mfw=%u nr=%u normal=%u ver=%u.%u.%u.%u\n",
                         g_w.fw_path, (unsigned long long)g_w.fw_size, g_w.fw_mfw ? 1U : 0U, g_w.fw_nr,
                         g_w.fw_normal, g_w.fw_ver[0], g_w.fw_ver[1], g_w.fw_ver[2], g_w.fw_ver[3]);
    } else {
        n += wifi_printf(buf + n, cap - n, "fw: not loaded\n");
    }

#ifdef DRIVER_WIFI_RTW89_PORT
    {
        extern uint32_t rtw89_smoke_iso;
        extern uint32_t rtw89_smoke_cfg1;
        extern bool rtw89_smoke_ok;
        n += wifi_printf(buf + n, cap - n, "port: smoke=%u iso=0x%08x cfg1=0x%08x\n", rtw89_smoke_ok ? 1U : 0U,
                         rtw89_smoke_iso, rtw89_smoke_cfg1);
    }
    {
        extern int rtw89_port_status_dump(char *buf, size_t len);
        extern bool rtw89_port_ok(void);
        extern bool rtw89_port_started(void);
        extern uint32_t rtw89_rx_beacons;
        extern uint32_t rtw89_assoc_ok;
        extern uint32_t rtw89_wpa_state;
        uint8_t wip[4], wmask[4], wgw[4];
        bool wl_up = wifi_netif_get_ip(wip, wmask, wgw) == 0;

        n += rtw89_port_status_dump(buf + n, (size_t)(cap - n));
        if (wl_up)
            n += wifi_printf(buf + n, cap - n,
                             "stage: M5 (wl0 up ip=%u.%u.%u.%u gw=%u.%u.%u.%u)\n", wip[0],
                             wip[1], wip[2], wip[3], wgw[0], wgw[1], wgw[2], wgw[3]);
        else
            n += wifi_printf(buf + n, cap - n, "stage: %s\n",
                             rtw89_wpa_state >= 4 ? "M4 (4-way done, CCMP data ok)"
                             : rtw89_assoc_ok ? "M3 (associated)"
                             : rtw89_rx_beacons ? "M2b (beacon rx)"
                             : rtw89_port_started() ? "M2 (MAC/BB/RF up)"
                             : rtw89_port_ok() ? "M1 (fw downloaded, efuse read)"
                             : "M0 (probe failed)");
    }
#else
    n += wifi_printf(buf + n, cap - n, "stage: M0 (no rtw89 port)\n");
#endif

    if (n > cap)
        n = cap;
    return n;
}

DRIVER_ENTRY(driver_rtl8852be) = {
    .name = "rtl8852be",
    .cls = DRV_WIFI,
    .phase = DRV_PHASE_NET,
    .start_phase = DRV_PHASE_COUNT,
    .probe = rtl8852be_probe,
};
