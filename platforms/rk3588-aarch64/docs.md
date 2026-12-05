# RK3588 速查

完整流程、原理和排错见同目录的 [`DEV_GUIDE.md`](DEV_GUIDE.md)。
这里只留最容易记错的几条：

- U-Boot 脚本源码：`platforms/rk3588-aarch64/boot.cmd`
- 编译脚本：`tools/mk_bootscr.sh rk3588-aarch64`
- 安装：把 `build/rk3588-aarch64/boot.scr` 放到 SD 卡 **p1 根目录**
  （`sudo cp ... /mnt/sda1/boot.scr`）
- 宿主机 TFTP：`tools/rk3588_tftp.sh`（网口 192.168.100.1/24）
- 电源：`tools/rk3588_power.py {on,off,cycle,status}`
  —— `/dev/ttyUSB1` 的 CH340 **TX 拉低（UART break）= 断电**，TX 空闲高 = 上电
- 串口：`/dev/ttyUSB0`，1500000 8N1
- U-Boot：SPI Flash `2025.04`，`bootcmd=bootflow scan -lb`，SD = `mmc1`
- 板载 2.5G 口是 **PCIe RTL8125**；冷启动 `Net: No ethernet found.` 正常，
  脚本里 `pci enum` + `bootdev hunt ethernet` 之后才有 `eth_rtl8169`
- U-Boot 不保存环境（`Loading Environment from nowhere`），网络参数必须由
  `boot.scr` 设置
