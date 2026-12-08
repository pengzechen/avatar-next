# Avatar OS - RK3588 TFTP kernel + SD rootfs
#
# 编译：tools/mk_bootscr.sh rk3588-aarch64
# 安装：SD 卡 p1 (FAT) 根目录。
#
# 与旧版 boot.cmd 的区别：rootfs 不再从 TFTP 读进 RAM，而是由内核的
# dwmmc 驱动从 SD 卡 p2 (ext4) 挂载。这样 rootfs 可写、重启后保留。
# 内核仍然走 TFTP，方便改代码后只重启不重烧 SD；TFTP 失败时回退到
# SD p1 上的 kernel_aarch64.bin（由 tools/make_sd_card.sh 放进去）。

setenv tftpblocksize 1468
setenv tftpwindowsize 1
setenv tftpdstp 69
setenv ipaddr 192.168.100.2
setenv serverip 192.168.100.1
setenv netmask 255.255.255.0

echo "Avatar OS: SD kernel + SD rootfs"

# 板载 RTL8125 在 PCIe 上；内核的 r8169 驱动直接用 U-Boot 枚举好的
# I/O BAR（0xf3100000），所以必须先跑 pci enum。
pci enum

# 正常路径：内核从 SD p1 读，rootfs 从 SD p2 挂。
# 这样不依赖网络，冷启动也最快；改了内核就 fatwrite 回 p1。
if fatload mmc 1:1 0x400000 kernel_aarch64.bin; then
    echo "  kernel loaded from SD p1 @ 0x00400000"
else
    echo "  SD kernel missing; trying TFTP fallback..."
    pci enum
    bootdev hunt ethernet
    # windowsize=1：实测 windowsize=32 时 U-Boot 的 TFTP 会丢/错块；
    # 内核只有 ~730 KiB，单窗口足够快。
    if tftp 0x400000 kernel_aarch64.bin; then
        echo "  kernel loaded from TFTP @ 0x00400000"
    else
        echo "ERROR: no kernel (SD p1 and TFTP both failed)"
        exit
    fi
fi

# eMMC: U-Boot 先选中卡并做一次写，把卡/控制器留在 selected+TRAN 的
# 可写状态；内核的 inherit-selected 路径不再发 CMD7/CMD16/CMD0，直接
# 读 GPT、rw 挂载 /data。LBA 34 在分区外，写内核前 512 字节是安全的。
if mmc dev 0 0 1; then
    mmc write 0x400000 34 1
fi

echo "Starting Avatar OS (rootfs on SD p2)..."
go 0x400000
