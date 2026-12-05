# RK3588 速查

完整流程、原理和排错见同目录的 [`DEV_GUIDE.md`](DEV_GUIDE.md)。

- SD 布局：p1 512 MiB FAT（boot.scr + 内核）、p2 8 GiB ext4 Avatar
  rootfs（gcc/g++/python3）、p3 剩余 ext4 data
- 制作卡：`sudo tools/make_sd_card.sh --device /dev/sda --yes`（会清空整张卡）
- rootfs：`make PLATFORM=rk3588-aarch64 ROOTFS=virtio ROOTFS_IMG_MB=4096
  GCC_DEV=1 PYTHON_DEV=1 rootfs`
- 内核：`make PLATFORM=rk3588-aarch64 kernel LOG=info SMP=8`，
  `platform.conf` 的 `block.driver = "dwmmc"`
- 启动：SPI U-Boot → SD p1 `boot.scr` → SD p1 内核 → dwmmc → p2 ext4
- U-Boot 脚本源码：`platforms/rk3588-aarch64/boot.cmd`
- 电源：`tools/rk3588_power.py {on,off,cycle,status}`
  —— `/dev/ttyUSB1` CH340 **TX 拉低（UART break）= 断电**，空闲高 = 上电
- 串口：`/dev/ttyUSB0`，1500000 8N1
- TFTP 只用于取内核再 `fatwrite` 回 p1；`tftpwindowsize=1`（32 会错块），
  不要 tftp 后直接 `go`
- U-Boot 不保存环境，网络参数每次都要设

- 以太网：板载 RTL8125（PCIe），`driver/eth/r8169.c`，纯轮询；
  `boot.scr` 先 `pci enum`，I/O BAR `0xf3100000`；板子 IP
  `192.168.100.2/24`，PC `192.168.100.1`
- SSH 已可用（root 登录/pty/命令）；RX 环 16 描述符修复了 KEX 卡住；
  rootfs 没有 scp/sftp，大流量 cat 仍有 dropbear/ksock 流式问题
