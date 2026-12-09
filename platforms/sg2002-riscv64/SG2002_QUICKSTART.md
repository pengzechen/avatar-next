# Avatar OS on SG2002 —— 上板快速开始

这份文档说明怎么把 Avatar OS 跑在 **SG2002** 板子上。本文实测于 **Milk-V Duo S**
（CV181xh / SG2002，512 MB，无 SPI flash）；仓库原始配置面向 LicheeRV Nano，
两者的板级差异见 [SG2002_PORTING.md](SG2002_PORTING.md)。

不修改 Boot ROM / FSBL / OpenSBI / U-Boot，全部复用官方固件；换回原来的卡就回到原系统。
为什么这样、踩过哪些坑，见 [SG2002_PORTING.md](SG2002_PORTING.md) 的「启动链」与
「移植过程与 Bug 记录」。

## 0. 你需要准备

- Milk-V Duo S 板子 + 电源
- **USB-TTL 串口线**（3.3V 电平）
- SD 卡（**≥ 194 MiB**，建议 8 GB 以上正规品牌卡）
- 读卡器
- 一台带串口终端和读卡器的电脑

三个文件：

| 文件 | 大小 | 校验 | 从哪来 |
| --- | ---: | --- | --- |
| `fip.bin` | 492,032 B | md5 `d050e28c4ab136fce27b3daadfe42daa`（本次固件；换固件版本会不同） | 官方 Duo S 镜像的 p1 根目录 |
| `rootfs-riscv64.img` | 67,108,864 B | md5 `d6285cb47bd293208f83bd0d9a9ee096` | 仓库自带 `imgs/rootfs-riscv64.img` |
| `boot.sd` | 约 300 KB | 用 `dumpimage -l` 验 | 按 [SG2002_PORTING.md](SG2002_PORTING.md) 的「打包 `boot.sd`」生成 |

`fip.bin` 从一张能启动的官方卡上拷：

```sh
sudo mount /dev/sdX1 /mnt          # 官方卡的 FAT 分区
cp /mnt/FIP.BIN ./fip.bin
sudo umount /mnt
```

如果是官方镜像文件而不是实体卡，先用 `fdisk -l 镜像.img` 看 p1 的起始扇区，再
`sudo mount -o loop,offset=$((起始扇区*512)) 镜像.img /mnt`。

主机工具：

```sh
sudo apt install dosfstools e2fsprogs util-linux u-boot-tools device-tree-compiler xz-utils
```

编译内核还需要仓库默认的 musl 工具链（[musl.cc](https://musl.cc/riscv64-linux-musl-cross.tgz)）：

```sh
wget https://musl.cc/riscv64-linux-musl-cross.tgz
tar xf riscv64-linux-musl-cross.tgz
export PATH=$PWD/riscv64-linux-musl-cross/bin:$PATH
riscv64-linux-musl-gcc --version     # GCC 11.2.1
```

## 1. 接串口线

板子上有一个 DEBUG UART 排针（UART0，3.3V TTL），丝印一般是 `DEBUG_UART` / `UART0`，
三根针：**GND / TX / RX**。

| USB-TTL | 板子 |
| --- | --- |
| GND | GND |
| RXD | TX |
| TXD | RX |

> ⚠️ **不要接 VCC/5V**，板子自己供电。

串口参数：**115200 8N1，无流控**。

```sh
picocom -b 115200 /dev/ttyUSB0     # 退出：Ctrl+A 再 Ctrl+X
```

> ⚠️ **不要用 `cat /dev/ttyUSB0 | tee log` 来交互**。那个管道只收不发，
> 你在里面敲字根本不会发到板子上 —— 会误判成"板子不收输入"。

## 2. 造 SD 卡

> ⚠️ 下面会把 `/dev/sdX` 整盘覆盖，先 `lsblk` 确认设备名。命令在仓库根目录执行。

```sh
sudo sfdisk /dev/sdX <<'EOF'
label: dos
start=1,     size=262144,  type=c, bootable
start=262145, size=4096,   type=0
start=266241, size=131072, type=83
EOF

sudo partprobe /dev/sdX          # 让内核重新读取分区表，否则下一步找不到 sdX1
sudo mkfs.fat -F 16 -n BOOT /dev/sdX1
sudo dd if=imgs/rootfs-riscv64.img of=/dev/sdX3 bs=4M conv=fsync status=progress
```

对应布局（512 字节扇区）：

| 分区 | 起始 LBA | 大小 | 类型 | 内容 |
| --- | ---: | ---: | --- | --- |
| p1 | 1 | 128 MiB | `0x0c` FAT16 | `FIP.BIN`、`BOOT.SD` |
| p2 | 262145 | 2 MiB | `0x00` | 占位，不参与挂载 |
| p3 | 266241 | 64 MiB | `0x83` ext4 | rootfs |

两点说明：

- **p1 起始 LBA 用上表的值（1）。** 这是实测能启动的布局。改动这一项之后如果
  串口一个字都没有，先把它改回来。
- p3 大小与 `rootfs-riscv64.img` 一致（64 MiB）。

## 3. 把文件放进 p1

```sh
sudo mount /dev/sdX1 /mnt
sudo cp fip.bin /mnt/FIP.BIN
sudo cp boot.sd /mnt/BOOT.SD
sync && sudo umount /mnt
```

**Boot ROM 认的是 `fip.bin` 这个文件名和文件头的 `CVBL01` 魔数**。FAT 不区分大小写，
所以写 `FIP.BIN` 也可以；但文件必须放在 p1 根目录。

## 4. 上电

插卡、接串口、给电即可。U-Boot 会自动从 p1 读 `boot.sd`（FIT 格式）并在校验通过后
跳到内核，**不需要敲任何命令**。

（自动引导窗口只有 1 秒，想打断进 U-Boot 命令行几乎来不及。）

## 5. 看到什么算成功

```text
FSBL Jb2829:g6b03c2762:2025-05-30T14:51:40+08:00
cv181x DDR init.
DDR BIST PASS
Jump to monitor at 0x80000000.
OPENSBI: next_addr=0x80200020 arg1=0x80080000
OpenSBI v0.9
U-Boot 2021.10 (May 30 2025 - 14:51:17 +0800)soph
DRAM:  510 MiB
Boot from SD ...
<你的 boot.sd 字节数> bytes read in ... ms (... MiB/s)
## Loading kernel from FIT Image at 81800000 ...
   Load Address: 0x80200000
   Entry Point:  0x80200000
   Verifying Hash Integrity ... crc32+ OK
Starting kernel ...

[INFO] === Avatar OS Kernel riscv64 build ... ===
[INFO] PMM: base=0x80000000 size=256MB ...
[INFO] [PLIC] initialized base=0xffffffc070000000
[INFO] [sdblk] capacity = <卡的容量> MiB
[INFO] [fs] root: MBR p3 (ext4, 64 MiB)
[INFO] [fs] Root filesystem mounted successfully at '/'
[INFO] [busybox_loader] Loading /busybox from filesystem...
/ #
```

**验收标准：出现 `/ #` 并且敲字有回显。**

## 6. 常见问题

| 现象 | 原因 |
| --- | --- |
| 串口一个字都没有，红灯常亮 | p1 没有 `fip.bin`，或文件名/魔数不对 |
| 有 U-Boot，但 `Verifying Hash Integrity ... FAIL` | `boot.sd` 不是合法 FIT，或 DTB 与配置名对不上 |
| `[fs] this platform expects an MBR partition table` | 卡不是 MBR（例如误用 GPT） |
| `[fs] no ext4 partition found` | ext4 不是第一个 `0x83` 分区 |
| 看到 `/ #` 但敲字没反应 | ①在 `cat \| tee` 窗口里敲的 ②RX 引脚接触不良 |
| 反复刷 `U-Boot ...` + `Unknown command 'U-Boot'` | RX 浮空被串扰，检查接线与接触 |
| `[WARN] link still DOWN ...` | **以太网**没插网线，不是驱动失败（WiFi 是另一回事：硬件在，但仓库没有它的驱动） |
