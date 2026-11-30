# Avatar OS on SpacemiT K3 —— 上板快速开始

这份文档说明怎么把 Avatar OS 跑在 **SpacemiT K3 CoM260 IFX** 板子上。
全程只读 SD 卡，**不会写入板子的 eMMC/UFS**，断电重上电就回到原来的系统。

## 0. 你需要准备

- K3 CoM260 IFX 板子 + 电源
- **USB-TTL 串口线**（3.3V 电平）
- 一张 SD 卡（里面有 ext4 分区即可；用之前那块装过 Linux 的卡也行）
- 两个文件（别人给你的）：
  - `kernel_riscv64.bin`
  - `rootfs-riscv64.img`
- 一台带串口终端和读卡器的电脑

文件校验（可选，确认没传坏）：

| 文件 | 大小 | sha256 |
| --- | --- | --- |
| `kernel_riscv64.bin` | 590,601 B | `9d25d98c906627ecb5a3aff4d707a1a78a370da9e473cb8686c5bd041f33438c` |
| `rootfs-riscv64.img` | 268,435,456 B | `1c73b16db8703d53a2872f5f718180d2ccadb7adde1f0382ff627ab283c608d3` |

## 1. 接串口线

板子上有一个 DEBUG UART 排针（UART0，3.3V TTL），一般丝印是 `DEBUG_UART` / `UART0`，三根针：**GND / TX / RX**。

接线（USB-TTL ↔ 板子）：

| USB-TTL | 板子 |
| --- | --- |
| GND | GND |
| RXD | TX |
| TXD | RX |

> ⚠️ **不要接 VCC/5V**，板子自己供电。

串口参数：**115200 8N1，无流控**。

Linux 上打开串口（任选一个）：

```sh
picocom -b 115200 /dev/ttyUSB0     # 退出：Ctrl+A 再 Ctrl+X
# 或
screen /dev/ttyUSB0 115200         # 退出：Ctrl+A 再 K
# 或
minicom -D /dev/ttyUSB0 -b 115200
```

## 2. 把两个文件放进 SD 卡

SD 卡的**第一个分区**（p1）是 ext4，把两个文件放到卡里的 `/k3/` 目录。

先确认是哪块盘（**别写错盘**）：

```sh
lsblk -f
```

然后：

```sh
sudo mount /dev/sdX1 /mnt          # sdX 换成你的卡，比如 sda
sudo mkdir -p /mnt/k3
sudo cp kernel_riscv64.bin rootfs-riscv64.img /mnt/k3/
sync
sudo umount /mnt
```

> `rootfs-riscv64.img` 是**一个 256MB 的文件**（裸 ext4 镜像），不是要 dd 到卡上的分区镜像，按普通文件拷进去就行。

## 3. 进入 U-Boot

1. 把 SD 卡插回板子；
2. 打开串口终端；
3. 上电，**在串口里按住 `s` 键大约 10 秒**，打断自动启动。

看到 `=>` 提示符就成功了。

## 4. 看门狗（新版内核可跳过）

> **当前仓库构建的内核会在启动时自动关闭看门狗，可以跳过这一步。**
> 判断方法：启动日志里出现
> `[wdt] K3 watchdog disabled (en=0, ...)` 就说明已经关了。
> 只有旧内核（没有这行日志）才需要按下面手动关。

板子的 vendor U-Boot 会启动一个 **60 秒超时的硬件看门狗**，并自己喂狗。
跳进 Avatar 之后没人喂的话，**60 秒后板子会自动复位**（看起来像"自己重启"，其实系统没崩）。

在 U-Boot 里执行：

```text
wdt list
```

会列出看门狗设备（这块板子通常是 `watchdog@d4014000`，如果还有 PMIC 的也要关）。对每一个执行：

```text
wdt dev <上面列出的名字>
wdt stop
```

例如：

```text
wdt dev watchdog@d4014000
wdt stop
```

> 如果提示 `Unknown command 'wdt'`：说明这版 U-Boot 没带看门狗命令，可以直接下一步。
> 这种情况下内核能正常跑，但大约 60 秒后会复位，属于已知问题。

## 5. 启动 Avatar OS

在 `=>` 下依次执行（`load` 读的是 SD 卡上的文件）：

```text
load mmc 0:1 0x140000000 /k3/kernel_riscv64.bin
load mmc 0:1 0x160000000 /k3/rootfs-riscv64.img
go 0x140000000
```

也可以一行执行：

```text
load mmc 0:1 0x140000000 /k3/kernel_riscv64.bin && load mmc 0:1 0x160000000 /k3/rootfs-riscv64.img && go 0x140000000
```

第二条是 256MB 的 rootfs，会打印类似 `268435456 bytes read in ...`，等它读完即可。

## 6. 看到什么算成功

```text
## Starting application at 0x140000000 ...
[INFO] ... === Avatar OS Kernel riscv64 build ... ===
[INFO] ... PMM: base=0x100000000 size=2048MB ...
[INFO] ... [fs] Root filesystem mounted successfully at '/'
[INFO] ... [cpu] RISC-V BSP hart=0 (a0 hint=1)
[INFO] ... [cpu] SMP: 8/8 CPU(s) online
[INFO] ... Preemptive scheduling enabled
/ #
```

看到 `/ #` 就进 shell 了，可以试试：

```sh
ls
ps
uname -a
cat /proc/rtstat
```

## 7. 常见问题

| 现象 | 处理 |
| --- | --- |
| 串口全是乱码 | 确认 115200 8N1、GND 接了、TX/RX 没接反 |
| `load` 报 `Unable to read file` | 先在 U-Boot 里 `ls mmc 0:1 /k3` 确认文件在；文件要放在 p1 的 `/k3/` 下 |
| 不知道 SD 是哪个设备号 | `mmc list`，通常是 `mmc 0` |
| 用 `fatload` 报错 | 这个分区是 ext4，用 `load`（或 `ext4load`），不要用 `fatload` |
| 启动约 60 秒后自己重启 | 第 4 步的看门狗没关掉 |
| `## Starting application at 0x140000000 ...` 后没任何输出 | 内核文件不完整/写坏了，重新拷一遍并核对 sha256 |
| 想回原来的系统 | 断电，重新上电，**不要按 `s`**，板子会从 eMMC/UFS 启动原来的 Linux |

## 附：回到原系统 / 注意事项

- 我们**没有写板子的 flash**，也没动 SD 卡上原来的内容（只在 p1 里加了 `/k3/` 两个文件）。
- 想回原系统：断电重上电，不打断 U-Boot 的自动启动即可。
