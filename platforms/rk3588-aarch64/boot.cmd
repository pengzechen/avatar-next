# Avatar OS - RK3588 TFTP boot script
#
# 编译（生成 boot.scr）：
#   tools/mk_bootscr.sh rk3588-aarch64
#
# 安装：把 build/rk3588-aarch64/boot.scr 放到 SD 卡启动分区根目录。
# U-Boot 的 bootcmd 是 `bootflow scan -lb`，boot_targets 里 mmc1 是 SD，
# 所以上电后会优先执行本脚本；没有 SD 时才会落到 pxe/dhcp。
#
# TFTP 目录里需要有两个文件：
#   kernel_aarch64.bin   （make PLATFORM=rk3588-aarch64 kernel 的产物）
#   rootfs-aarch64.img   （make PLATFORM=rk3588-aarch64 rootfs 的产物）

setenv tftpblocksize 1468
setenv tftpwindowsize 32
setenv tftpdstp 69
setenv ipaddr 192.168.100.2
setenv serverip 192.168.100.1
setenv netmask 255.255.255.0

echo "Avatar OS: TFTP boot from ${serverip}"

# 板载 2.5G 网口是 PCIe 的 RTL8125（GMAC 在 U-Boot 的 DT 里是 disabled）。
# 冷启动时 `Net: No ethernet found.`，必须先枚举 PCIe，再让 bootstd
# 绑定 eth 设备；否则 tftp 会直接报 "No ethernet found"。
pci enum
bootdev hunt ethernet

echo "Loading kernel from TFTP..."
if tftp 0x400000 kernel_aarch64.bin; then
    echo "  kernel loaded @ 0x00400000"
else
    echo "ERROR: kernel TFTP failed (server ${serverip}, file kernel_aarch64.bin)"
    exit
fi

echo "Loading rootfs from TFTP..."
if tftp 0x10000000 rootfs-aarch64.img; then
    echo "  rootfs loaded @ 0x10000000"
else
    echo "ERROR: rootfs TFTP failed (server ${serverip}, file rootfs-aarch64.img)"
    exit
fi

echo "Starting Avatar OS..."
go 0x400000
