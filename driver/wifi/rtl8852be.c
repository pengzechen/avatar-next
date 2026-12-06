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
#include "driver/wifi_data_path.h"
#include "driver/wifi_station.h"
#include "string.h"
#include "cache.h"
#include "mm/mm_vm.h"
#include "barrier.h"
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
#define PCI_CMD_INTX_DISABLE 0x0400U
#define PCI_STATUS_CAP_LIST 0x0010U

#define PCI_CAP_ID_PM   0x01U
#define PCI_CAP_ID_MSI  0x05U
#define PCI_CAP_ID_PCIE 0x10U
#define PCI_CAP_ID_MSIX 0x11U

#define PCI_VENDOR_ID_REALTEK  0x10ECU
#define PCI_DEVICE_ID_8852BE   0xB852U
#define PCI_DEVICE_ID_8852BE_2 0xB85BU

/* ── RK3588 PCIe2x1l0 APB（vendor 寄存器，不是 DBI/ATU）──────────── */
#define RK_PCIE_APB_LEGACY_STATUS 0x008U
#define RK_PCIE_APB_LEGACY_MASK   0x01CU
#define RK_PCIE_L0_LEGACY_IRQ     240U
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

/* DWC PCIe iMSI-RX / MSI controller registers (DBI offsets) */
#define DWC_MSI_ADDR_LO       0x820U
#define DWC_MSI_ADDR_HI       0x824U
#define DWC_MSI_INTR0_ENABLE  0x828U
#define DWC_MSI_INTR0_MASK    0x82CU
#define DWC_MSI_INTR0_STATUS  0x830U
#define RK_PCIE_L0_MSI_IRQ     241U
#define RK_PCIE_MSI_TARGET     0xF2000000U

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
    uint8_t msi_cap;
    uint32_t msi_enable_readback;
    uint32_t msi_misc_readback;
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

static inline void wifi_cfg_wr16(uint32_t off, uint16_t val)
{
    uint32_t v = wifi_cfg_rd32(off & ~0x3U);
    uint32_t sh = (off & 0x3U) * 8U;

    v &= ~(0xFFFFU << sh);
    v |= (uint32_t)val << sh;
    wifi_cfg_wr32(off & ~0x3U, v);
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
            g_w.msi_cap = ptr;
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

static bool rtl8852be_setup_intx(void)
{
    uint16_t cmd = wifi_cfg_rd16(PCI_CFG_COMMAND);
    uint16_t msi_flags = 0;

    cmd &= (uint16_t)~PCI_CMD_INTX_DISABLE;
    cmd |= PCI_CMD_MEM_SPACE | PCI_CMD_BUS_MASTER;
    wifi_cfg_wr16(PCI_CFG_COMMAND, cmd);

    if (g_w.cap_msi && g_w.msi_cap) {
        msi_flags = wifi_cfg_rd16(g_w.msi_cap + 2U);
        if (msi_flags & 1U) {
            wifi_cfg_wr16(g_w.msi_cap + 2U, (uint16_t)(msi_flags & ~1U));
            msi_flags &= (uint16_t)~1U;
        }
    }

    /* 清 legacy pending，unmask INTA（line 0）；mask 位在 [7:0]，unmask 在 [23:16]。 */
    write32(0x0000000FU, (volatile void *)(g_w.apb + RK_PCIE_APB_LEGACY_STATUS));
    uint32_t mask = read32((const volatile void *)(g_w.apb + RK_PCIE_APB_LEGACY_MASK));
    mask &= ~0x1U;
    mask |= 0x00010000U;
    write32(mask, (volatile void *)(g_w.apb + RK_PCIE_APB_LEGACY_MASK));

    KLOG_INFO("[rtl8852be] INTx prepared: irq=%u cmd=0x%04x msi_cap=0x%02x msi_flags=0x%04x apb_mask=0x%08x\n",
              RK_PCIE_L0_LEGACY_IRQ, cmd, g_w.msi_cap, msi_flags, mask);
    return true;
}

/*
   ── GICv3 ITS/LPI（RK3588 pcie2x1l0）────────────────────────────
   设备只实现了 MSI，没有可用的 INTx/iMSI-RX。RK3588 的 MSI 必须走
   GICv3 ITS：DeviceID 0x2000，EventID 0，LPI INTID 8192，collection 0
   指向 CPU0 的 GICR RD_base。
*/
#define RK_ITS_PA       0xFE640000U
#define RK_GICR_PA      0xFE680000U
#define RK_ITS_TRANSLATER (RK_ITS_PA + 0x10040U)
#define RK_ITS_DEVID    0x2000U
#define RK_ITS_LPI      8192U

static uint64_t g_its_dev_l1[8192] __attribute__((aligned(65536)));
static uint64_t g_its_dev_l2[8192] __attribute__((aligned(65536)));
static uint16_t g_its_col_table[32768] __attribute__((aligned(65536)));
static uint64_t g_its_itt[256] __attribute__((aligned(4096)));
static uint8_t g_its_cmdq[64U * 1024U] __attribute__((aligned(65536)));
static uint8_t g_its_prop[65536] __attribute__((aligned(65536)));
static uint8_t g_its_pend[65536] __attribute__((aligned(65536)));
static bool g_its_ready;

static void its_cmd_write(uint64_t *base, unsigned idx, uint64_t c0, uint64_t c1, uint64_t c2, uint64_t c3)
{
    base[idx * 4U + 0U] = c0;
    base[idx * 4U + 1U] = c1;
    base[idx * 4U + 2U] = c2;
    base[idx * 4U + 3U] = c3;
}

static bool its_wait_ready(uintptr_t its, uint32_t expected)
{
    for (unsigned i = 0; i < 1000000U; i++) {
        if (read32((const volatile void *)(its + 0x0090U)) >= expected)
            return true;
        timer_delay_us(1);
    }
    return false;
}

static bool rtl8852be_its_init(void)
{
    uintptr_t its = device_mmio((uintptr_t)RK_ITS_PA);
    extern uintptr_t gicv3_current_gicr_pa(void);
    uint64_t gicr_pa = gicv3_current_gicr_pa();
    uintptr_t gicr;

    if (!gicr_pa)
        gicr_pa = (uint64_t)RK_GICR_PA;
    gicr = device_mmio((uintptr_t)gicr_pa);
    uint64_t typer, baser0, baser1, cbaser;
    uint32_t ctlr;
    uint64_t l1_pa = virt_to_phys(g_its_dev_l1);
    uint64_t l2_pa = virt_to_phys(g_its_dev_l2);
    uint64_t col_pa = virt_to_phys(g_its_col_table);
    uint64_t itt_pa = virt_to_phys(g_its_itt);
    uint64_t cmd_pa = virt_to_phys(g_its_cmdq);
    uint64_t prop_pa = virt_to_phys(g_its_prop);
    uint64_t pend_pa = virt_to_phys(g_its_pend);
    uint64_t col_target;

    memset(g_its_dev_l1, 0, sizeof(g_its_dev_l1));
    memset(g_its_dev_l2, 0, sizeof(g_its_dev_l2));
    /* device table 用两级 indirect：GITS_BASER0 指向 L1，L1[1] 指向 L2。 */
    g_its_dev_l1[1] = l2_pa | (1ULL << 63);
    /* 按 vendor DTE 观察值尝试：高 0x2000 + ITT 地址 + valid/size。 */
    g_its_dev_l2[0] = 0x0000200000dc1001ULL;
    g_its_col_table[0] = 0x8000;
    memset(g_its_col_table, 0, sizeof(g_its_col_table));
    memset(g_its_itt, 0, sizeof(g_its_itt));
    memset(g_its_cmdq, 0, sizeof(g_its_cmdq));
    memset(g_its_prop, 0, sizeof(g_its_prop));
    memset(g_its_pend, 0, sizeof(g_its_pend));


    typer = read64((const volatile void *)(its + 0x0008U));
    /*
       RK3588 的 ITS 没有置 GITS_TYPER.PTA，MAPC 的目标不是 RD 物理地址，
       而是 GICR_TYPER.CPU_NUMBER（线性 CPU 号）放在 bits[31:16]。
    */
    col_target = ((read64((const volatile void *)(gicr + 0x0008U)) >> 8) & 0xFFFFU) << 16;
    if (!(typer & 1U)) {
        KLOG_WARN("[rtl8852be] ITS: PLPIS not supported (typer=0x%llx)\n", (unsigned long long)typer);
        return false;
    }

    /* 关 ITS，等 quiescent，再编程表。 */
    ctlr = read32((const volatile void *)(its + 0x0000U));
    if (ctlr & 1U) {
        write32(ctlr & ~1U, (volatile void *)(its + 0x0000U));
        for (unsigned i = 0; i < 1000000U; i++) {
            if (read32((const volatile void *)(its + 0x0000U)) & (1U << 31))
                break;
            timer_delay_us(1);
        }
    }

    /*
       BASER0: device table，32 页(128 KiB)，entry 8B，type=device。
       BASER1: collection table，1 页，entry 8B，type=collection。
    */
    baser0 = (l1_pa & 0x0000FFFFFFFFFFF0ULL) | 0U | (2ULL << 8) | (7ULL << 48) | (1ULL << 56) | (1ULL << 62) | (1ULL << 63);
    baser1 = (col_pa & 0x0000FFFFFFFFFFF0ULL) | 0U | (2ULL << 8) | (1ULL << 48) | (4ULL << 56) | (1ULL << 63);
    write64(baser0, (volatile void *)(its + 0x0100U));
    write64(baser1, (volatile void *)(its + 0x0108U));

    /* Command queue: 16 页 = 64 KiB。 */
    cbaser = (cmd_pa & 0x0000FFFFFFFFF000ULL) | 15U | (1ULL << 63);
    write64(cbaser, (volatile void *)(its + 0x0080U));
    write32(0, (volatile void *)(its + 0x0088U));

    /* LPI property/pending table：IDbits=12 -> 8192 项；INTID 8192 的 property byte 在 0。 */
    g_its_prop[0] = 0x03; /* enabled + Group1 */
    clean_dcache_range(g_its_prop, sizeof(g_its_prop));
    clean_dcache_range(g_its_pend, sizeof(g_its_pend));
    clean_dcache_range(g_its_dev_l1, sizeof(g_its_dev_l1));
    clean_dcache_range(g_its_dev_l2, sizeof(g_its_dev_l2));
    clean_dcache_range(g_its_col_table, sizeof(g_its_col_table));
    clean_dcache_range(g_its_itt, sizeof(g_its_itt));

    ctlr = read32((const volatile void *)(gicr + 0x0000U));
    if (ctlr & 1U) {
        write32(ctlr & ~1U, (volatile void *)(gicr + 0x0000U));
        for (unsigned i = 0; i < 1000000U; i++) {
            if (!(read32((const volatile void *)(gicr + 0x0000U)) & (1U << 31)))
                break;
            timer_delay_us(1);
        }
    }
    write64(prop_pa | 15U, (volatile void *)(gicr + 0x0070U));
    write64(pend_pa, (volatile void *)(gicr + 0x0078U));
    ctlr = read32((const volatile void *)(gicr + 0x0000U)) | 1U;
    write32(ctlr, (volatile void *)(gicr + 0x0000U));
    for (unsigned i = 0; i < 1000000U; i++) {
        if (!(read32((const volatile void *)(gicr + 0x0000U)) & (1U << 31)))
            break;
        timer_delay_us(1);
    }

    /* ITS 必须先 enable，后面排队的命令才会被消费。 */
    ctlr = read32((const volatile void *)(its + 0x0000U)) | 1U;
    write32(ctlr, (volatile void *)(its + 0x0000U));

    /* 诊断：跳过 MAPD，手动 DTE/CTE 后 MAPC/INVALL/MAPTI。 */
    its_cmd_write((uint64_t *)g_its_cmdq, 0, 0x09U, 0, col_target | 1ULL | (1ULL << 63), 0);
    its_cmd_write((uint64_t *)g_its_cmdq, 1, 0x05U, 0, col_target, 0);
    its_cmd_write((uint64_t *)g_its_cmdq, 2, 0x0DU, 0, 1ULL, 0);
    its_cmd_write((uint64_t *)g_its_cmdq, 3, 0x05U, 0, col_target, 0);
    its_cmd_write((uint64_t *)g_its_cmdq, 4, 0x0AU | ((uint64_t)RK_ITS_DEVID << 32),
                  ((uint64_t)RK_ITS_LPI << 32) | 0U, 1ULL, 0);
    its_cmd_write((uint64_t *)g_its_cmdq, 5, 0x05U, 0, col_target, 0);
    clean_dcache_range(g_its_cmdq, 6U * 32U);
    barrier_sync();
    write32(6U * 32U, (volatile void *)(its + 0x0088U));
    bool drained = its_wait_ready(its, 6U * 32U);
    if (!drained)
        KLOG_WARN("[rtl8852be] ITS command queue did not drain: cwriter=0x%08x creadr=0x%08x\n",
                  read32((const volatile void *)(its + 0x0088U)), read32((const volatile void *)(its + 0x0090U)));

    invalidate_dcache_range(g_its_dev_l1, sizeof(g_its_dev_l1));
    invalidate_dcache_range(g_its_dev_l2, sizeof(g_its_dev_l2));
    invalidate_dcache_range(g_its_itt, sizeof(g_its_itt));
    KLOG_INFO("[rtl8852be] ITS tables: l1_pa=0x%llx l2_pa=0x%llx itt_pa=0x%llx col_pa=0x%llx col_target=0x%llx\n",
              (unsigned long long)l1_pa, (unsigned long long)l2_pa, (unsigned long long)itt_pa,
              (unsigned long long)col_pa, (unsigned long long)col_target);
    KLOG_INFO("[rtl8852be] ITS entries: l1[1]=0x%llx l2[0]=0x%llx itt[0]=0x%llx\n",
              (unsigned long long)g_its_dev_l1[1], (unsigned long long)g_its_dev_l2[0],
              (unsigned long long)g_its_itt[0]);
    uintptr_t gicd = device_mmio(0xFE600000U);
    KLOG_INFO("[rtl8852be] GIC: gicd_typer=0x%08x gicr_typer=0x%llx propbaser=0x%llx pendbaser=0x%llx\n",
              read32((const volatile void *)(gicd + 0x0004U)),
              (unsigned long long)read64((const volatile void *)(gicr + 0x0008U)),
              (unsigned long long)read64((const volatile void *)(gicr + 0x0070U)),
              (unsigned long long)read64((const volatile void *)(gicr + 0x0078U)));
    KLOG_INFO("[rtl8852be] ITS ready: typer=0x%llx baser0=0x%llx baser1=0x%llx cbaser=0x%llx ctlr=0x%08x gicr=0x%08x\n",
              (unsigned long long)typer, (unsigned long long)read64((const volatile void *)(its + 0x0100U)),
              (unsigned long long)read64((const volatile void *)(its + 0x0108U)),
              (unsigned long long)read64((const volatile void *)(its + 0x0080U)),
              read32((const volatile void *)(its + 0x0000U)), read32((const volatile void *)(gicr + 0x0000U)));
    g_its_ready = true;
    return true;
}

int rtl8852be_msi_irq(void)
{
    return g_its_ready ? (int)RK_ITS_LPI : 0;
}

static void rtl8852be_msi_setup(void)
{
    uint32_t misc = read32((const volatile void *)(g_w.dbi + 0x8BCU));

    (void)misc;
    g_w.msi_enable_readback = g_its_ready ? 1U : 0U;
    g_w.msi_misc_readback = 0;
    KLOG_INFO("[rtl8852be] MSI path: its=%u target=0x%08x irq=%u\n", g_its_ready ? 1U : 0U,
              g_its_ready ? RK_ITS_TRANSLATER : RK_PCIE_MSI_TARGET, g_its_ready ? RK_ITS_LPI : RK_PCIE_L0_MSI_IRQ);
}

/* 由 shim 在注册好 GIC handler 后调用：打开设备 MSI enable。 */
void rtl8852be_msi_enable(void)
{
    if (!g_w.cap_msi || !g_w.msi_cap)
        return;

    uint32_t target = g_its_ready ? RK_ITS_TRANSLATER : RK_PCIE_MSI_TARGET;

    wifi_cfg_wr16(g_w.msi_cap + 4U, (uint16_t)(target & 0xFFFFU));
    wifi_cfg_wr16(g_w.msi_cap + 6U, (uint16_t)((target >> 16) & 0xFFFFU));
    wifi_cfg_wr16(g_w.msi_cap + 8U, 0);
    wifi_cfg_wr16(g_w.msi_cap + 10U, 0);
    wifi_cfg_wr16(g_w.msi_cap + 12U, 0);
    uint16_t flags = wifi_cfg_rd16(g_w.msi_cap + 2U);
    wifi_cfg_wr16(g_w.msi_cap + 2U, (uint16_t)(flags | 1U));
    KLOG_INFO("[rtl8852be] MSI enabled: cap=0x%02x flags=0x%04x addr=0x%08x its=%u\n", g_w.msi_cap,
              wifi_cfg_rd16(g_w.msi_cap + 2U), target, g_its_ready ? 1U : 0U);
}

bool rtl8852be_msi_ack(void)
{
    uint32_t status = read32((const volatile void *)(g_w.dbi + DWC_MSI_INTR0_STATUS));

    if (!(status & 1U))
        return false;
    write32(1U, (volatile void *)(g_w.dbi + DWC_MSI_INTR0_STATUS));
    return true;
}

/* shim IRQ 桥用它确认/清除 RK3588 legacy pending。 */
bool rtl8852be_pci_irq_ack(void)
{
    uint32_t status = read32((const volatile void *)(g_w.apb + RK_PCIE_APB_LEGACY_STATUS));

    if (!(status & 0x1U))
        return false;
    write32(0x00000001U, (volatile void *)(g_w.apb + RK_PCIE_APB_LEGACY_STATUS));
    return true;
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
    rtl8852be_its_init();
    rtl8852be_msi_setup();
    rtl8852be_check_mmio();
    rtl8852be_fw_probe();

#ifdef DRIVER_WIFI_RTW89_ADAPTER
    /* 验证上游 rtw89 的 struct/hci_ops/MMIO 路径已能在内核里跑 */
    extern void rtw89_adapter_smoke_test(uintptr_t mmio_va);
    rtw89_adapter_smoke_test(device_mmio(RTL8852BE_MMIO_PA));

    /* 走上游 rtw89_pci_probe()（core_init/chip_info_setup/资源映射） */
    extern int rtw89_adapter_probe(uintptr_t cfg_va, uintptr_t bar2_va);
    (void)rtw89_adapter_probe(g_w.cfg, device_mmio(RTL8852BE_MMIO_PA));
    /* 上游 probe 可能清过 DBI，最后再确保 iMSI-RX 使能。 */
    rtl8852be_msi_setup();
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

    if (g_w.apb) {
        n += wifi_printf(buf + n, cap - n,
                         "irq: cmd=0x%04x msi_cap=0x%02x msi_flags=0x%04x apb_status=0x%08x apb_mask=0x%08x pin=%u line=%u\n",
                         wifi_cfg_rd16(PCI_CFG_COMMAND), g_w.msi_cap,
                         (g_w.cap_msi && g_w.msi_cap) ? wifi_cfg_rd16(g_w.msi_cap + 2U) : 0,
                         read32((const volatile void *)(g_w.apb + RK_PCIE_APB_LEGACY_STATUS)),
                         read32((const volatile void *)(g_w.apb + RK_PCIE_APB_LEGACY_MASK)), wifi_cfg_rd8(0x3DU),
                         wifi_cfg_rd8(0x3CU));
        n += wifi_printf(buf + n, cap - n,
                         "msi: readback=0x%08x misc=0x%08x dbi_enable=0x%08x mask=0x%08x status=0x%08x\n",
                         g_w.msi_enable_readback, g_w.msi_misc_readback,
                         read32((const volatile void *)(g_w.dbi + DWC_MSI_INTR0_ENABLE)),
                         read32((const volatile void *)(g_w.dbi + DWC_MSI_INTR0_MASK)),
                         read32((const volatile void *)(g_w.dbi + DWC_MSI_INTR0_STATUS)));
    }

    if (g_w.fw_path) {
        n += wifi_printf(buf + n, cap - n, "fw: %s size=%llu mfw=%u nr=%u normal=%u ver=%u.%u.%u.%u\n",
                         g_w.fw_path, (unsigned long long)g_w.fw_size, g_w.fw_mfw ? 1U : 0U, g_w.fw_nr,
                         g_w.fw_normal, g_w.fw_ver[0], g_w.fw_ver[1], g_w.fw_ver[2], g_w.fw_ver[3]);
    } else {
        n += wifi_printf(buf + n, cap - n, "fw: not loaded\n");
    }

#ifdef DRIVER_WIFI_RTW89_ADAPTER
    {
        extern uint32_t rtw89_smoke_iso;
        extern uint32_t rtw89_smoke_cfg1;
        extern bool rtw89_smoke_ok;
        n += wifi_printf(buf + n, cap - n, "port: smoke=%u iso=0x%08x cfg1=0x%08x\n", rtw89_smoke_ok ? 1U : 0U,
                         rtw89_smoke_iso, rtw89_smoke_cfg1);
    }
    {
        extern int rtw89_adapter_status_dump(char *buf, size_t len);
        extern bool rtw89_adapter_ok(void);
        extern bool rtw89_adapter_started(void);
        struct wifi_station_stats st;
        bool wl_up = wifi_data_path_is_ready();

        wifi_station_get_stats(&st);
        n += rtw89_adapter_status_dump(buf + n, (size_t)(cap - n));
        if (wl_up)
            n += wifi_printf(buf + n, cap - n, "stage: M5 (wl0 up, DHCP)\n");
        else
            n += wifi_printf(buf + n, cap - n, "stage: %s\n",
                             st.wpa_state >= 4 ? "M4 (4-way done, CCMP data ok)"
                             : st.assoc_ok ? "M3 (associated)"
                             : st.rx_beacons ? "M2b (beacon rx)"
                             : rtw89_adapter_started() ? "M2 (MAC/BB/RF up)"
                             : rtw89_adapter_ok() ? "M1 (fw downloaded, efuse read)"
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
