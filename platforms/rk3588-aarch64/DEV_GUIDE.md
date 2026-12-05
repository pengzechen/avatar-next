# RK3588 真机开发环境

本文件记录当前这台 RK3588（Orange Pi 5 Plus，8 GiB）的实测启动链路。
已经跑通：**断电 → 上电 → SPI U-Boot → SD 卡 `boot.scr` → PCIe 网口 TFTP
→ 内核 + rootfs → 8/8 核 busybox shell**。

```
宿主机 (192.168.100.1)                       RK3588 (192.168.100.2)
  enx207bd2d4d4e9  ──── 网线 ────  2.5G 网口 (PCIe RTL8125)
  tools/tftp-server.py              SPI U-Boot 2025.04
  /dev/ttyUSB0  ──── 调试串口 ────  UART2 1500000 8N1
  /dev/ttyUSB1  ──── 继电器 ──────  板子电源
```

## 1. 编译

```bash
make PLATFORM=rk3588-aarch64 kernel rootfs LOG=info SMP=8 -j$(nproc)
```

产物（TFTP 根目录直接用它）：

| 文件 | 加载地址 |
|------|----------|
| `build/rk3588-aarch64/kernel_aarch64.bin` | `0x00400000` |
| `build/rk3588-aarch64/rootfs-aarch64.img` | `0x10000000`（128 MiB） |

> ⚠️ `rootfs` 的镜像大小必须等于 `platform.conf` 里的 `rootfs.size`
> （128 MiB）；ramblk 直接把这段物理内存当块设备，镜像多大就映射多大。

## 2. 宿主机网络 + TFTP

```bash
tools/rk3588_tftp.sh
```

脚本会把 `enx207bd2d4d4e9` 配成 `192.168.100.1/24`，然后以
`build/rk3588-aarch64/` 为根启动 `tools/tftp-server.py`（需要 root：
AF_PACKET 原始套接字）。这些默认值可用环境变量覆盖：

```bash
RK3588_IFACE=eth0 RK3588_HOST_IP=192.168.100.1 tools/rk3588_tftp.sh
tools/rk3588_tftp.sh --no-net      # 网口已配好，只起服务
```

U-Boot 端用 `blksize=1468 + windowsize=32`，实测大文件约 **10 MiB/s**，
128 MiB rootfs 约 13 秒。

## 3. U-Boot 脚本（SD 卡启动）

U-Boot 的 `bootcmd` 是 `bootflow scan -lb`，`boot_targets` 第一个是
`mmc1`（SD）。所以只要 SD 启动分区根目录有 `boot.scr`，上电就会先执行它。

```bash
# 1) 编译脚本
tools/mk_bootscr.sh rk3588-aarch64
#    输出 build/rk3588-aarch64/boot.scr（源文件 platforms/rk3588-aarch64/boot.cmd）

# 2) 装到 SD 卡启动分区（/mnt/sda1 是 p1 的挂载点）
[ -f /mnt/sda1/boot.scr.orig ] || sudo cp /mnt/sda1/boot.scr /mnt/sda1/boot.scr.orig
sudo cp build/rk3588-aarch64/boot.scr /mnt/sda1/boot.scr
sync
```

脚本做的事：

1. `pci enum` + `bootdev hunt ethernet` —— 板载 2.5G 口是 **PCIe RTL8125**，
   U-Boot 冷启动时打印 `Net: No ethernet found.` 是正常的；GMAC 节点在
   U-Boot 的 DT 里是 `disabled`，不要试图去开它。枚举 PCIe 后会出现
   `eth_rtl8169` 设备。
2. `tftp 0x400000 kernel_aarch64.bin`
3. `tftp 0x10000000 rootfs-aarch64.img`
4. `go 0x400000`

## 4. 串口、电源与自动重启

```bash
# 串口（单独占用 /dev/ttyUSB0；用 minicom 前先关掉其它占用者）
minicom -D /dev/ttyUSB0 -b 1500000
# 或者直接抓日志
stty -F /dev/ttyUSB0 1500000 raw -echo
cat /dev/ttyUSB0 > res.txt &

# 电源：/dev/ttyUSB1 的 CH340 TX 接继电器控制端
tools/rk3588_power.py status
tools/rk3588_power.py off          # 后台进程保持 UART break，TX 低 = 断电
tools/rk3588_power.py on           # 释放 break，TX 高 = 上电
tools/rk3588_power.py cycle --wait 25
```

> 关键点：断电不是发某个字节，而是**把 TX 拉低并保持住**（UART break）。
> `off` 会 fork 一个常驻 holder 进程占着串口；holder 一退出串口关闭、TX
> 回高，板子立即上电。所以 `on` 实际是发 SIGTERM 杀掉 holder。
> 如果 `off` 之后手动 kill 了 holder，板子会自己上电，这是预期行为。

一次完整的无人值守验证：

```bash
tools/rk3588_power.py cycle --wait 25
stty -F /dev/ttyUSB0 1500000 raw -echo
timeout 40 cat /dev/ttyUSB0
# 注意：切换板子电源可能让 CH340 短暂重枚举。如果 cat 抓到空文件，
# 重新执行一次 cat（或直接用 minicom）即可；这不代表板子没启动。
```

看到下面两行就算成功：

```
[INFO][C0] kernel/main.c:324: [cpu] SMP: 8/8 CPU(s) online
/ #
```

## 5. 排错

| 现象 | 原因 / 处理 |
|------|-------------|
| U-Boot 启动时 `Net: No ethernet found.` | 正常。脚本里的 `pci enum` + `bootdev hunt ethernet` 会绑定 PCIe RTL8125 |
| `No partition table - mmc 1` | SD 没插 / p1 没有分区表；Avatar 的 `boot.scr` 在 p1 根目录 |
| `*** ERROR: 'serverip' not set` | U-Boot 环境是 `Loading Environment from nowhere`，每次上电都是默认值；boot.scr 里必须自己 `setenv` |
| TFTP 超时 | 宿主机没配 192.168.100.1、tftp-server 没起、或防火墙拦了 UDP 69 |
| 只有 1/8 核 online | 从 U-Boot 长时间 warm 运行后直接 `go` 偶发；完整断电再上电后实测稳定 8/8。若冷启动仍复现，看 `kernel/task/aarch64/cpu_startup.c` 的 PSCI 日志 |
| rootfs 挂载失败 | 镜像不是 128 MiB，或没有加载到 `0x10000000` |

U-Boot 版本：`U-Boot 2025.04`（SPI Flash，`Trying to boot from SPI`）。
它不保存环境（`Loading Environment from nowhere`），所以所有网络参数都由
`boot.scr` 设置，不要依赖 `saveenv`。
