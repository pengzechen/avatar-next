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
  /dev/ttyUSB1  ──── 调试串口 ────  UART2 1500000 8N1
  /dev/ttyUSB0  ──── 继电器 ──────  板子电源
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
- CMD6 切 **High Speed 50 MHz**（失败回退 25 MHz），4-bit；
- 默认 PIO 轮询（`DWMMC_IDMAC=0`；IDMAC 实现保留为对照开关），
  FIFO 数据口在 **0x200**（不是 0x100）；
- 单条 CMD17/18/24/25 最多 **1 MiB**（2000 扇区），更大请求切块；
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

```bash
# C. 卡在笔记本时，只更新 p1 内核/boot.scr + p2 rootfs（保留 p3）
sudo tools/update_sd_rootfs.sh --device /dev/sda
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


## 7. SD 性能现状（实测）

RK3588 的 dwmmc 驱动已经在 ACMD6 之后用 **CMD6 (SWITCH_FUNC)** 把卡切到
**High Speed 50 MHz**。同一张卡、4K ext4 rootfs 的实测：

| 项目 | 25 MHz | 50 MHz HS |
|------|--------|-----------|
| 文件顺序读（4 MiB dd） | 5.5 MB/s | **9.0 MB/s** |
| 文件写（4 MiB dd） | 386 KB/s | **442 KB/s** |
| 驱动 raw 1 MiB 写 | 5.9 MB/s | **10.4 MB/s** |
| 驱动 raw 1 MiB 读 | — | **11.7 MB/s** |
| 驱动 raw 256 KiB 写 | 5.7 MB/s | 5.7 MB/s（旧分块） |
| 驱动 raw 64 KiB 写 | 4.6 MB/s | 7.4 MB/s（旧分块） |
| 驱动 raw 4 KiB 写 | 0.76 MB/s | 0.76 MB/s |

> 2026-12-05 更新：单条命令从 64 KiB 提到 **1 MiB** 后，raw 1 MiB 写从
> 7.4 提升到 **10.4 MB/s**（省掉多次 CMD25 + Auto CMD12 的固定开销），
> 读 **11.7 MB/s**。同条件 IDMAC（`DWMMC_IDMAC=1`）是写 10.1 / 读 11.4，
> **没有更快**：瓶颈在卡和 50 MHz 4-bit 总线（理论 25 MB/s），不在 CPU
> 搬运，所以默认保持 PIO。
>
> 复测：`make PLATFORM=rk3588-aarch64 BLOCK=ramblk DWMMC_TEST=1 \
> DWMMC_TEST_WRITE=1 kernel`（默认 PIO；加 `DWMMC_IDMAC=1` 对照），
> 串口搜 `[dwmmc] bench`。基准写 MBR 和 p1 之间的空闲 LBA 34..2033，
> 不碰分区。

**瓶颈不在驱动的顺序吞吐**：raw 1 MiB 已经到 10.4 MB/s。问题在文件系统路径：

- lwext4 把 1 MiB 文件写拆成上千个 **2–4 KiB** 的 bwrite，且 LBA **不连续**
  （journal / 元数据和数据交错），每次小写都要等卡编程；
- 卡对小随机写的延迟约 5 ms，这是 **卡本身的随机写性能**；
- 试过 32 KiB ext4：lwext4 拆成 2 KiB 且 LBA 不连续，写反而降到
  0.21 MB/s；64 KiB ext4 能挂载但文件访问失败（QEMU 里 `/bin/sh` ENOMEM），
  所以 rootfs 保持 **4 KiB 块**；
- 试过 256 KiB 写合并缓存：因为 bwrite 的 LBA 本身不连续，缓存只能按
  2–4 KiB 刷，吞吐没有提升，已移除（避免错误的掉电语义）。

**建议**：
1. 写密集型场景换 **A1/A2 规格的 SD 卡**——随机写差距最大，这是当前最有效
   的提升；
2. 顺序读写已经接近这张卡 @50 MHz HS 的上限（10–12 MB/s）；要再高需要
   **1.8 V SDR104/DDR52**（硬件电压切换 + 调相），或者换更快的卡。
   IDMAC 在 50 MHz 下没有收益，已保留为 `DWMMC_IDMAC=1` 对照；
3. 文件/命令启动延迟的下一层不在 dwmmc：内核 ELF loader 每次 exec 都从卡
   重读整个二进制（strip 后 busybox 1.24 MB，约 0.11 s @ 11.7 MB/s）。
   加文件 page cache / 只读 PT_LOAD / 常驻 ELF 映像，才能把 warm exec
   从 ~0.12 s 降到毫秒级；
4. 如果以后接受掉电一致性风险，可以做 **journal-aware write-back cache**
   （按 LBA 合并、journal 前强制 flush），不要把普通 reorder cache 用在
   ext4 journal 上。


### 7.1 文件数据块缓存与命令启动

lwext4 的 `ext4_block_readbytes()` 走 `bdif->bread` 直接读块设备，**不经过**
`ext4_bcache`（后者只缓存元数据/间接块）。所以 python/g++ 每次启动都要把
libpython/libstdc++/stdlib 从 SD 重读一遍，1.8 s 的 Python 启动主要耗在这里。

`driver/blk/blk_cache.c` 在块设备接口下加了一层 4 KiB 粒度的 LRU 读缓存
（96 MiB 上限、按需分配；写路径只失效，write-through，不改变掉电语义）。
lwext4、ELF loader、file-backed mmap 都会经过它。

RK3588 实测（`/etc/rcS` 后台预热 python 常见模块/g++ 后，登录即命中）：

| 命令 | 优化前 | 优化后 |
|------|--------|--------|
| `/bin/busybox true` | 0.13 s | **0.00 s** |
| `python3 --version` | 1.80 s | **0.04 s** |
| `g++ --version` | 0.40 s | **0.02 s** |
| `python3 -c 'import json,re,os,sys'` | 1.8 s（冷） | **0.33 s**（已缓存） |

- `/etc/rcS` 里的预热在后台跑，不阻塞 shell：`python3 --version` +
  常见模块 import、`g++ --version`、一个 12 行的 `g++ -c` 小文件；
- 96 MiB 缓存足够同时装下 libpython + stdlib + g++/cc1plus 的热块；
- **g++ 真正编译小文件仍约 10 s**：`time` 显示 ~9.8 s user、0.1 s sys，
  是 cc1plus 的 CPU 时间（板子当前 CPU 频率/单核性能），不是读盘；
  块缓存解决的是 I/O，不解决 CPU；
- 缓存实现是全局的（当前只有 dwmmc 根盘使用）；写路径失效覆盖到的 4 KiB
  块，所以改写/编译/删除文件后读回不会拿到旧数据（已在板上验证）。

## 8. 以太网（板载 RTL8125）

板载 2.5G 口是 PCIe 的 RTL8125，驱动在
[`driver/eth/r8169.c`](../../driver/eth/r8169.c)，纯轮询（不注册 INTx）。

- `boot.scr` 在 `go` 之前执行 **`pci enum`**；U-Boot 把 RTL8125 的
  I/O BAR 映射到 CPU 物理地址 **`0xf3100000`**（实测 8/16/32-bit 访问都
  正常），内核 r8169 直接用它。
- DMA 描述符/缓冲在 **`0xEC000000`**：这段在 `0xC0000000-0xFFFFFFFF`
  的 Device 映射里，PMM 不用，CPU/NIC 天然一致，不需要 cache 维护。
- 板子 IP：**`192.168.100.2/24`**，网关/PC 是 `192.168.100.1`。
  改 `net/net.c` 里的 `PLATFORM_RK3588` 分支。
- 实测（`ping` 56/800/1400 字节、kernel TCP echo `:1234`、HTTP `:80`）
  全部正常；host 侧 USB 网卡是 100M，所以链路协商到 100M full。
- 如果网线插在另一个 RTL8125 口上，I/O BAR 可能是 `0xf4100000`，
  改 `platform.conf` 的 `eth.base` 即可。
- **SSH**：dropbear 已可用。`ssh root@192.168.100.2` 能登录、分配 pty、
  执行命令。之前卡在 `expecting SSH2_MSG_KEX_ECDH_REPLY` 的根因是 r8169
  只有 1 个 RX 描述符：SSH KEX 的 TCP 突发把 RX 停住。现在 RX 环是
  **256 个描述符（512 KiB）**、TX 环 **16 个**，并会清
  RxFIFOOver/RxOverflow。

### 8.1 吞吐实测与 pip 慢的真正位置

r8169 改成 RX 256 / TX 16 + 非阻塞 TX 后，从宿主本地 HTTP 下载到
**`/dev/null`**（不落盘）：

| 数据量 | 时间 | 吞吐 |
|---|---|---|
| 5 MiB | 0.45 s | **~11.1 MB/s（≈89 Mbps）** |
| 10 MiB | 0.91 s | **~11.0 MB/s** |
| 256 MiB | 22.6 s | **~11.3 MB/s（≈91 Mbps）** |

这已经贴着 host 侧 USB `cdc_ncm` 100M 网卡的线速。之前每次下载刷屏的
`rx status=0x0015/0x0011` 是 RX overflow；日志本身在 1.5 Mbaud 串口上
一行 ~0.5 ms，会把 net-poll 卡住，形成「溢出→打日志→更溢出」的正反馈。
现在只记前 3 次和每 1024 次；TX 也只在环满时才等最老描述符，不再在
lwIP 发 ACK 时卡住 RX 回收。

但同样的 5 MiB 写到 **`/tmp`（SD ext4）要 27.2 s**（~193 KiB/s）：

```text
5 MiB -> /dev/null : 0.45 s
5 MiB -> /tmp      : 27.2 s   (sys 27.0 s)
```

所以 `pip install pandas` 的 12.5 MB wheel **不是网络慢，是 SD 文件写慢**：
pip 一边收一边写 cache/解包到 `site-packages`，lwext4 的 2–4 KiB 随机写
受卡的程序延迟限制。96 MiB 块缓存只加速读（`driver/blk/blk_cache.c`
是 read-only + 写失效），不加速写。

- rootfs 里没有 `scp`/`sftp`（dropbearmulti 不带 scp），需要传文件时
  可以用 `ssh ... 'cat > ...'`；注意大流量 `cat` 目前仍有 dropbear/ksock
  的流式数据问题（`nc`/内核 TCP 64 KiB 已 md5 校验通过，说明网卡和
  TCP 路径正常）。

### 8.2 20 MB 以上下载停住：已修复（ksocket 上限，不是网卡）

以前这里记的是「host `cdc_ncm` 在 20 MB 以上丢一个包 → `snd_wnd` 缩到
2029 → 5/10 MiB 稳定、20/50 MiB 会停，要换稳定网卡」。丢包只是触发条件，
真正根因在 `kernel/linux/net/ksocket.c`：

- `ksock_tcp_recv_cb()` 把 60000 字节写死成未读队列上限；
- lwIP 补乱序空洞时交上来的 pbuf 链可以接近整个 `TCP_WND`（64240），
  超过 60000 的链被**永远**拒收 → 进 `pcb->refused_data`；
- 之后 `tcp_in.c` 在 `refused_data != NULL && tcplen > 0` 且窗口非 0 时
  既不重投递、也不回 ACK，重传段被静默丢弃；
- 应用侧队列没有数据，`poll()` 不可读，永远不会 `tcp_recved()` → 窗口
  永久停在 2029（= 64240 - 62211），下载彻底停住。

修复是把上限改成 `TCP_WND`（64240 < 65535，u16 链长不会回绕），并加
`_Static_assert`。修复后在 0.1% / 0.5% / 1% netem 丢包下，256 MB 都完整
下完；1% 丢包复测窗口最低到 1460（在途约 62780 字节，远超旧上限），
690 次重传后仍 rc=0。clean 22.6 s。
根因、抓包证据和验证数据见
[`docs/bugfix/RK3588_ETH_TCP_STALL.md`](../../docs/bugfix/RK3588_ETH_TCP_STALL.md)。

宿主侧另有一个坑：`enx207bd2d4d4e9` 上的 `192.168.100.1/24` 原来是手工
地址，板子重启/链路 down-up 后会被 NetworkManager 清掉（U-Boot TFTP 报
`ARP Retry count exceeded`）。现已加进 `k3-direct` profile，重启后仍在；
换机器/profile 被删时补：

```bash
sudo nmcli con mod k3-direct +ipv4.addresses 192.168.100.1/24
sudo nmcli device reapply enx207bd2d4d4e9
```
