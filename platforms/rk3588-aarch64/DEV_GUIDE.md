# RK3588 真机开发环境

本文件记录当前这台 RK3588（Orange Pi 5 Plus，8 GiB）的实测启动链路。

已经跑通：

**断电 → 上电 → SPI U-Boot → SD p1 `boot.scr` → SD p1 内核 → RK3588
dwmmc 驱动 → SD p2 ext4 rootfs（可写）→ 8/8 核 busybox shell**

rootfs 里的 **gcc / g++ / python3 已实测可用**，重启后 `/persist-test`
仍然存在（SD 卡持久化）。

```
SD 卡布局（MBR）
  p1  512 MiB  FAT32   boot.scr + kernel_aarch64.bin
  p2  8 GiB    ext4    Avatar rootfs（GCC / Python，可写）
  p3  剩余      ext4    data（内核暂不自动挂载）

宿主机 (192.168.100.1)                       RK3588 (192.168.100.2)
  enx207bd2d4d4e9  ──── 网线 ────  2.5G 网口 (PCIe RTL8125)
  /dev/ttyUSB0  ──── 调试串口 ────  UART2 1500000 8N1
  /dev/ttyUSB1  ──── 继电器 ──────  板子电源
```

## 1. 编译

rootfs（含 GCC/Python）：

```bash
make PLATFORM=rk3588-aarch64 ROOTFS=virtio ROOTFS_IMG_MB=4096 \
     GCC_DEV=1 PYTHON_DEV=1 rootfs -j$(nproc)
```

> `ROOTFS=virtio` 只是为了绕过 ramblk 的 128 MiB 上限（`ROOTFS_IMG_MB=4096`），
> 生成的仍是一张普通 ext4 rootfs，和内核用哪个块驱动无关。
> GCC/Python overlay 缓存在 `build/gcc-dev-aarch64/`、`build/python-dev-aarch64/`。

内核：

```bash
make PLATFORM=rk3588-aarch64 kernel LOG=info SMP=8 -j$(nproc)
```

`platform.conf` 里已经是 `block.driver = "dwmmc"`；产物：

| 文件 | 去向 |
|------|------|
| `build/rk3588-aarch64/kernel_aarch64.bin` | SD p1 |
| `build/rk3588-aarch64/rootfs-aarch64.img` | SD p2（dd + resize2fs） |
| `build/rk3588-aarch64/boot.scr` | SD p1 |

## 2. 制作 SD 卡

```bash
sudo tools/make_sd_card.sh --device /dev/sda --yes
```

脚本会：

1. 校验不是系统盘，卸载该盘所有分区；
2. 清 GPT/MBR，建 MBR：p1 512 MiB FAT32、p2 8 GiB ext4、p3 剩余 ext4；
3. p1 放 `boot.scr` + 内核（TFTP 失败时的回退）；
4. p2 写入 4 GiB rootfs 镜像，然后 `e2fsck` + `resize2fs` 扩到 8 GiB；
5. p3 格式化为 `data`。

⚠️ 会清空整张卡。只对读卡器里的 SD 卡执行，别传 `nvme0n1`。

## 3. 启动流程

`boot.scr`（[platforms/rk3588-aarch64/boot.cmd](platforms/rk3588-aarch64/boot.cmd)）
先 `fatload mmc 1:1` 从 SD p1 读内核，再 `go 0x400000`。正常路径**不碰网络**。

内核里的 `driver/blk/dwmmc.c` 初始化 `0xfe2c0000` 的 DesignWare MMC：

- 复位控制器，识别时钟用最大分频（≈100–400 kHz）；
- CMD0/CMD8/ACMD41/CMD2/CMD3/CMD9/CMD7/ACMD6，4-bit；
- 工作时钟 25 MHz（SD 默认速度；50 MHz/HS 需要 CMD6 + 相位校准，后续再加）；
- PIO 轮询，FIFO 数据口在 **0x200**（不是 0x100）；
- 多块传输后等 Auto CMD12 完成，再用 `fs/init.c` 的 MBR 解析挂 p2 到 `/`、
  p1 到 `/boot`。

## 4. 串口、电源、重启

```bash
# 串口
minicom -D /dev/ttyUSB0 -b 1500000
# 或
stty -F /dev/ttyUSB0 1500000 raw -echo
cat /dev/ttyUSB0

# 电源：/dev/ttyUSB1 的 CH340 TX 接继电器
tools/rk3588_power.py status
tools/rk3588_power.py off          # 后台进程保持 UART break，TX 低 = 断电
tools/rk3588_power.py on           # 释放 break，TX 高 = 上电
tools/rk3588_power.py cycle
```

> `off` 会 fork 一个常驻 holder 占着串口；holder 退出 = TX 回高 = 板子上电。
> 手动 kill holder 会让板子自己上电，这是预期行为。
> SD-first 启动不初始化 PCIe 网口，所以上电后 `status` 里 `carrier=down`
> 是正常的；看串口提示符，不要用 `--wait` 等链路。

验证持久化：

```bash
# 在板子 shell 里
echo sd-persist-ok > /persist-test
# rootfs 没有 sync 命令（内核也没实现 sync 系统调用）；
# lwext4 的块写是同步落到 SD 的。

tools/rk3588_power.py cycle --hold 2
sleep 15  # 等内核 + busybox 起来
# 再进 shell：
cat /persist-test      # 应输出 sd-persist-ok
```

验证工具链：

```bash
gcc --version
g++ --version
python3 --version
cd /root/demo && make && ./hello && ./hello++
```

## 5. 更新内核

正常路径内核在 SD p1，不自动走 TFTP。两种更新方式：

```bash
# A. 把卡插回笔记本
sudo mount /dev/sda1 /mnt
sudo cp build/rk3588-aarch64/kernel_aarch64.bin /mnt/
sudo umount /mnt
```

```text
# B. 在 U-Boot 里用 TFTP 取，再 fatwrite 回 p1（不要直接 go）
setenv ipaddr 192.168.100.2
setenv serverip 192.168.100.1
setenv netmask 255.255.255.0
setenv tftpwindowsize 1
pci enum
bootdev hunt ethernet
tftp 0x400000 kernel_aarch64.bin
crc32 0x400000 $filesize
fatwrite mmc 1:1 0x400000 kernel_aarch64.bin $filesize
reset
```

> **TFTP 的两个坑**：
> ① `tftpwindowsize=32` 时实测会丢/错块，内核 CRC 对不上；必须用 `1`。
> ② 用 `tftp` 直接加载内核再 `go` 目前会卡在 `## Starting application`
> （SD `fatload` 同一镜像可以启动）。所以 TFTP 只用来取文件 + `fatwrite`，
> 正常启动走 SD p1。

## 6. 排错

| 现象 | 原因 / 处理 |
|------|-------------|
| `fs] root: MBR p2` 后挂载失败 | p2 不是 ext4 / rootfs 镜像没写进去；重跑 `tools/make_sd_card.sh` |
| `no SD card detected` | 卡没插好，或 U-Boot 没给 SD 供电；先确认 U-Boot `mmc info` 能看到卡 |
| `LBA0: sig=0xaa55 p1_type=0x0c` | 正常：MBR + FAT32 p1 |
| g++ 链接时 `Unknown syscall: 216` | 内核缺 `mremap`；非致命，`hello++` 仍能生成并运行 |
| `df: /: can't find mount point` | 当前 `/proc/mounts` 没暴露根挂载；不影响读写 |
| `sync: not found` | rootfs 没装 sync applet，内核也没有 sync 系统调用；块写本身是同步的 |
| p3 数据区 | 已格式化但内核不自动挂载；需要时再补 `/dev` + mount 支持 |

U-Boot 版本：`U-Boot 2025.04`（SPI Flash）。它不保存环境，网络参数每次都要设。
