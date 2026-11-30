# SpacemiT K3 移植笔记（k3-riscv64）

状态：**平台骨架已入库，能在 QEMU 之外编译出 kernel/rootfs；尚未上板**。
硬件参数已用板上的 vendor Linux 6.18 + vendor U-Boot 2022.10 实测确认；
剩下的未知项都在「上板后要验证」的小节里。

## 1. 硬件事实

| 项目 | 值 | 来源 |
| --- | --- | --- |
| 板子 | **SpacemiT K3 CoM260 IFX**（Firefly 载板） | `/proc/device-tree/model` |
| SoC / 核 | SpacemiT K3，8 × X100（RVA23，含 H/V/Sstc/Smaia/Ssaia） | upstream k3.dtsi |
| DRAM | **0x1_0200_0000..0x2_FFFF_FFFF（8GiB）** | U-Boot `bdinfo` |
| U-Boot 重定位 | 0x2_FDE9_F000；LMB reserved 自 0x2_FBD81_000 起 | `bdinfo` |
| `kernel_addr_r` | **0x1_4000_0000** | `printenv` |
| `fdt_addr_r` | 0x1_3800_0000 | `printenv` |
| UART0（debug） | **0xD4017000**，8250/DW 兼容，`reg-shift=2`，14.7MHz，IRQ 42 | upstream DT / Linux `console=ttyS0` |
| timebase | 24MHz | DT `/cpus/timebase-frequency` |
| 中断控制器 | **AIA：APLIC 0xE0804000 + IMSIC 0xE0400000 —— 没有 PLIC** | Linux dmesg `riscv-aplic` / `riscv-imsic` |
| OpenSBI | 1.6（SBI v2.0：TIME/IPI/RFENCE/HSM/SRST/DBCN 都有） | Linux dmesg |
| 存储 | 板载 UFS（`c0e00000.ufshc`）；SD 是 `mmc 0`，p1 = **ext4** | dmesg / U-Boot `ls mmc 0:1` |

关键差异（相对 SG2002）：

1. **没有 PLIC**。K3 是 RVA23 + AIA，外部中断走 APLIC → IMSIC 的 MSI 通路。
   `driver/irq/plic.c` 在这块板子上一条寄存器都写不进去。
   本平台新增 `driver/irq/aia.c`，目前**只接管 S 模式 timer/IPI**，
   APLIC/IMSIC 的 MSI 通路是 TODO。
2. **DRAM 在 4GiB 以上，且低 32MiB 被 vendor firmware 占用**
   （`mmode_resv0` / `rcpu0` / `rcpu1` / `vdev` / `rpmi` / `dpu_reserved`）。
   启动页表按 1GiB 粒度最多铺两条 RAM 窗口，所以 platform.conf 先只声明
   前 2GiB，并把 0x100000000 起的一整段用 extra reserve 排除掉。
3. 外设区在 **0xC0000000..0xFFFFFFFF**（UART/APLIC/IMSIC/CLINT），
   `mem_layout.h` 为此补了第三个 1GiB MMIO 窗口。
4. SD 卡 p1 是 **ext4**（板上之前用过的 rootfs），所以 U-Boot 侧用
   `load` / `ext4load`，**不是 `fatload`**。

## 2. 当前实现

| 文件 | 内容 |
| --- | --- |
| `platforms/k3-riscv64/platform.conf` | 内存/设备画像；`kernel.load = 0x140000000` |
| `platforms/k3-riscv64/platform.c` | 复用 `platforms/common/platform_ops.c` |
| `driver/irq/aia.c` | AIA 后端：timer + IPI；外部中断 TODO |
| `include/arch/riscv64/mem_layout.h` | 增加 0xC0000000 1GiB MMIO 窗口 |
| `tools/gen_platform.py` / `mk/toolchain.mk` | 支持 `kernel.load`（RISC-V 物理加载基址） |

构建：

```sh
make PLATFORM=k3-riscv64 LOG=info kernel -j8
make PLATFORM=k3-riscv64 rootfs
ls -l build/k3-riscv64/kernel_riscv64.bin build/k3-riscv64/rootfs-riscv64.img
```

`readelf -h build/k3-riscv64/kernel_riscv64.elf` 的 Entry 必须是
`0x140000000`，与 `kernel.load`、U-Boot 的 `kernel_addr_r` 三者一致。

## 3. 上板启动（不动 UFS 上的原系统）

思路与 SG2002 相同：把 kernel/rootfs 放进 SD 卡，用板上 vendor U-Boot
加载进内存，再 `go` 过去。UFS/eMMC 上的 vendor Linux 完全不动，
断电重上电就回到原系统。

### 3.1 进 U-Boot 命令行

上电时**按住 `s` 约 10 秒**（串口终端或 USB 键盘）打断 autoboot，得到 `=>`。

### 3.2 把文件放进 SD 卡

SD 卡是 `mmc 0`，p1 是 ext4（板子之前用过的 rootfs）。在板子的 vendor
Linux 里直接挂载拷进去即可（也可以把卡插到开发机上拷）：

```sh
mkdir -p /mnt/sd
mount /dev/mmcblk0p1 /mnt/sd
mkdir -p /mnt/sd/k3
cp kernel_riscv64.bin  /mnt/sd/k3/
cp rootfs-riscv64.img  /mnt/sd/k3/
sync
umount /mnt/sd
```

`rootfs-riscv64.img` 是 256MiB 的裸 ext4（**文件**，不是分区镜像），
里面带 busybox/LTP/guest 镜像，所以比 SG2002 那份大。

### 3.3 U-Boot 里启动

```text
load mmc 0:1 0x140000000 k3/kernel_riscv64.bin
load mmc 0:1 0x160000000 k3/rootfs-riscv64.img
go 0x140000000
```

如果 SD 卡不是 `mmc 0`，先用 `mmc list` / `ls mmc 0:1` 确认。
U-Boot 里没有 `load` 时用 `ext4load`（参数相同）。

预期输出：

1. 首先出现 **`K`**（`_start` 第一条，验证 `go` 真的跳进来了），
   紧跟着 **`M`**（`mmu_init` 之后，验证已切到本内核页表）。这两个是
   `boot/riscv64/boot.S` 里 `PLATFORM_K3` 的早期打点，直接写 UART0，
   不依赖本内核任何初始化。**TODO(k3): 跑通 shell 之后删掉。**
2. 然后是 klog 的 `=== Avatar OS Kernel riscv64 build ... ===`，
   以及 PMM / driver / timer 的初始化日志。
3. 如果 rootfs 加载地址/大小对不上，会看到 `[fs] ext4_mount failed`。

首次上板的排障判据：

| 现象 | 说明 |
| --- | --- |
| 连 `K` 都没有 | `go` 没跳到内核（看 U-Boot 是否打印 `Starting application at 0x140000000`），或 UART0 不是这个基址 |
| 有 `K`、没有 `M` | 卡在 `mmu_init`（页表映射/satp 切换） |
| `K`、`M` 都有、没有 klog | 卡在 `clear_bss` / `kernel_main` 早期，优先查加载地址和 RAM 窗口 |
| 有横幅、`ext4_mount failed` | rootfs 没加载到 `0x160000000`，或大小与 `MEM_ROOTFS_SIZE` 不一致 |

## 4. 已知缺口 / 下一步

1. **APLIC + IMSIC 外部中断**（`driver/irq/aia.c`）：接上 UART RX、SD、USB
   中断。当前控制台轮询、rootfs 走 ramblk。
2. **>2GiB DRAM**：`mem_layout.h` 的 RAM 窗口目前最多两条（2GiB）。
   要用满 8GiB，需要按 `PLATFORM_MEM_RAM_SIZE` 展开 N 条 1GiB 窗口。
3. **Zicbom**：`-march=rv64gc` 没带 `_zicbom`，`rvplatform.h` 会退化成
   `RV_CMO_NONE`。SD/USB 这类 DMA 设备接上之前要补 `-march`。
4. **存储**：UFS 没有驱动；SD 走 `sdblk` 需要先在 1 里补中断。
5. **SMP**：第一次先 `SMP=1`；跑通后再 `SMP=8`（SBI HSM + IPI 已在
   aia 后端里实现）。

## 5. 串口/工具

- 串口：UART0，**115200 8N1**，3.3V USB-TTL（GND 必须接）。
- vendor Linux 上查硬件：

```sh
cat /proc/device-tree/model; echo
free -h
cat /proc/cmdline
dmesg | grep -iE "opensbi|sbi|ufs|mmc|sdhci|spacemit|aplic|imsic"
cat /proc/iomem | head -40
```
