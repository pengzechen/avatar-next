/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   hci.c — rtw89 兼容层的 HCI/MMIO 实现（第一版：MMIO + 内存 + smoke test）

   只实现 FWDL 路径最先用到的几项：
     - readl/writel/readb/writeb：BAR2 上的 MMIO（0xf2200000，M0 已验证）
     - os_kmalloc/kzalloc/kfree：转发到内核分配器
     - 一个自定义 hci_ops，让上游的 rtw89_read32/write32 内联函数真的能跑

   smoke test 不初始化 MAC/固件，只证明"上游的 struct rtw89_dev +
   rtw89_read32() 这条路径在我们的内核里能编译、能链接、能读到真实寄存器"。
*/

#include "rtw89_os.h"
#include "core.h"
#include "reg.h"

#include "mmio.h"
#include "rtw89_adapter/adapter.h"

/* rtw89_os.h 把 kmalloc 定义成 (size, gfp) 的宏；这里要调内核的真函数 */
#undef kmalloc
#undef kzalloc
#undef kfree
#include "mm/kmalloc.h"

void *os_kmalloc(size_t size)
{
    return kmalloc(size);
}

void *os_kzalloc(size_t size)
{
    void *p = kmalloc(size);
    if (p)
        memset(p, 0, size);
    return p;
}

void os_kfree(const void *ptr)
{
    if (ptr)
        kfree((void *)ptr); /* kfree 不收 const；这里只是拆掉调用方给的 const 视图 */
}

void *os_vmalloc(size_t size)
{
    return kmalloc(size);
}

void os_vfree(const void *ptr)
{
    if (ptr)
        kfree((void *)ptr);
}

/* ── MMIO：rtw89 的 readl/writel 走这里 ───────────────────────── */
static uintptr_t g_rtw89_mmio_base;

void rtw89_adapter_set_mmio(uintptr_t va)
{
    g_rtw89_mmio_base = va;
}

uint32_t readl(const volatile void *addr)
{
    return read32(addr);
}

void writel(uint32_t val, volatile void *addr)
{
    write32(val, addr);
}

uint8_t readb(const volatile void *addr)
{
    return read8(addr);
}

void writeb(uint8_t val, volatile void *addr)
{
    write8(val, addr);
}

uint16_t readw(const volatile void *addr)
{
    return read16(addr);
}

void writew(uint16_t val, volatile void *addr)
{
    write16(val, addr);
}

/* ── 给 smoke test 用的最小 hci_ops ───────────────────────────── */
static uint32_t smoke_read32(struct rtw89_dev *rtwdev, uint32_t addr)
{
    (void)rtwdev;
    return read32((const volatile void *)(g_rtw89_mmio_base + addr));
}

static void smoke_write32(struct rtw89_dev *rtwdev, uint32_t addr, uint32_t data)
{
    (void)rtwdev;
    write32(data, (volatile void *)(g_rtw89_mmio_base + addr));
}

static uint8_t smoke_read8(struct rtw89_dev *rtwdev, uint32_t addr)
{
    (void)rtwdev;
    return read8((const volatile void *)(g_rtw89_mmio_base + addr));
}

static void smoke_write8(struct rtw89_dev *rtwdev, uint32_t addr, uint8_t data)
{
    (void)rtwdev;
    write8(data, (volatile void *)(g_rtw89_mmio_base + addr));
}

static uint16_t smoke_read16(struct rtw89_dev *rtwdev, uint32_t addr)
{
    (void)rtwdev;
    return read16((const volatile void *)(g_rtw89_mmio_base + addr));
}

static void smoke_write16(struct rtw89_dev *rtwdev, uint32_t addr, uint16_t data)
{
    (void)rtwdev;
    write16(data, (volatile void *)(g_rtw89_mmio_base + addr));
}

static const struct rtw89_hci_ops rtw89_smoke_hci_ops = {
    .read8 = smoke_read8,
    .read16 = smoke_read16,
    .read32 = smoke_read32,
    .write8 = smoke_write8,
    .write16 = smoke_write16,
    .write32 = smoke_write32,
};

/*
   在真机上跑一次：读 8852B 的 SYS_ISO_CTRL / SYS_CFG1，
   验证 struct rtw89_dev + hci.ops + rtw89_read32 这条路径。
*/
uint32_t rtw89_smoke_iso;
uint32_t rtw89_smoke_cfg1;
bool rtw89_smoke_ok;

void rtw89_adapter_smoke_test(uintptr_t mmio_va)
{
    static struct rtw89_dev rtwdev;

    rtw89_adapter_set_mmio(mmio_va);
    rtwdev.hci.ops = &rtw89_smoke_hci_ops;

    uint32_t iso = rtw89_read32(&rtwdev, R_AX_SYS_ISO_CTRL);
    uint32_t cfg1 = rtw89_read32(&rtwdev, R_AX_SYS_CFG1);

    rtw89_smoke_iso = iso;
    rtw89_smoke_cfg1 = cfg1;
    rtw89_smoke_ok = (iso != 0xFFFFFFFFU) || (cfg1 != 0xFFFFFFFFU);

    KLOG_INFO("[rtw89] port smoke: mmio=0x%lx iso=0x%08x cfg1=0x%08x\n", (unsigned long)mmio_va, iso, cfg1);
}
