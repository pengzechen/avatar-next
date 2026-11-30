# SpacemiT K3 移植笔记（k3-riscv64）

状态：**骨架已入库、能编译出 kernel_riscv64.bin；尚未上板**。
标 ⚠️ 的是上板后必须先用 U-Boot / vendor Linux 确认的假设。

## 1. 硬件事实（来自 upstream k3.dtsi / k3-pico-itx.dts，2025-12 系列）

| 项目 | 值 |
| --- | --- |
| SoC / 核 | SpacemiT K3，8 × X100（RVA23，含 H/V/Sstc/Smaia/Ssaia） |
| DRAM | 从 **0x1_0000_0000（4GiB 边界）** 开始，8/16/32GiB LPDDR5 |
| UART0（debug） | **0xD4017000**，8250/DW 兼容，`reg-shift=2`，输入时钟 14.7MHz，IRQ 42 |
| CLINT | 0xE081C000（timebase 24MHz，`/cpus/timebase-frequency`） |
| 中断控制器 | **AIA：APLIC 0xE0804000 + IMSIC 0xE0400000 —— 没有 PLIC** |
| 启动链 | BootROM → FSBL → OpenSBI(M) → vendor U-Boot(S) → Linux |

关键差异（相对 SG2002）：

1. **没有 PLIC**。K3 是 RVA23 + AIA，外部中断走 APLIC → IMSIC 的 MSI 通路。
   `driver/irq/plic.c` 在这块板子上一条寄存器都写不进去。
   本平台新增 `driver/irq/aia.c`，目前**只接管 S 模式 timer/IPI**，
   APLIC/IMSIC 的 MSI 通路是 TODO。
2. **DRAM 在 4GiB 以上**。启动页表（`include/arch/riscv64/mem_layout.h`）
   已经能映射它，但 1GiB 粒度只铺了两条 RAM 窗口，所以 platform.conf
   暂时只声明 2GiB。
3. 外设区在 **0xC0000000..0xFFFFFFFF**（UART/APLIC/IMSIC/CLINT），
   `mem_layout.h` 为此补了第三个 1GiB MMIO 窗口。

## 2. 当前实现

| 文件 | 内容 |
| --- | --- |
| `platforms/k3-riscv64/platform.conf` | 内存/设备画像；`kernel.load` 指定内核物理加载地址 |
| `platforms/k3-riscv64/platform.c` | 复用 `platforms/common/platform_ops.c` |
| `driver/irq/aia.c` | AIA 后端：timer + IPI；外部中断 TODO |
| `include/arch/riscv64/mem_layout.h` | 增加 0xC0000000 1GiB MMIO 窗口 |
| `tools/gen_platform.py` / `mk/toolchain.mk` | 支持 `kernel.load`（RISC-V 物理加载基址） |

构建：

```sh
make PLATFORM=k3-riscv64 LOG=info kernel -j8
ls -l build/k3-riscv64/kernel_riscv64.bin
```

链接地址（`readelf -h` 的 Entry）应为 `0x140000000`，必须和
`platform.conf` 的 `kernel.load` 一致。

## 3. 上板启动（不动 UFS/eMMC）

思路与 SG2002 相同：**SD/USB 上放 FAT 分区 + kernel/rootfs 两个文件，
用板上已有的 vendor U-Boot 把它们加载进内存，再 `go` 过去**。
eMMC/UFS 上原来的 Linux 完全不动，断电重上电就回到原系统。

### 3.1 进 U-Boot 命令行

K3 Pico-ITX 的 vendor U-Boot 默认 `bootdelay=0`，上电时**按住 `s` 约 10 秒**
（串口终端或 USB 键盘）即可打断 autoboot，得到 `=>` 提示符。
（来源：Debian wiki / Fedora wiki 的 K3 Pico-ITX 页面。）

### 3.2 确认地址（第一次必做）

```text
=> bdinfo
=> printenv kernel_addr_r fdt_addr_r bootargs
=> mmc list
=> ls mmc 0:1
```

把结果记下来，重点：

- `bdinfo` 的 **DRAM start / size / relocaddr**（U-Boot 自己占哪段）；
- `$kernel_addr_r` —— 想省事就直接用它作为 `kernel.load`；
- SD 卡是 `mmc 0` 还是 `mmc 1`（UFS 可能占掉一个号）。

拿到这些数据后回头改 `platforms/k3-riscv64/platform.conf`：

- `memory.ram` 的 base/size；
- `kernel.load`；
- `memory.reserves` 里 firmware 的范围（现在粗暴地保留到内核加载地址以下）。

### 3.3 部署与启动

SD 卡（或 U 盘）做一个 FAT 分区，放入：

- `kernel_riscv64.bin`（本平台构建产物）
- `rootfs.img`（`make PLATFORM=k3-riscv64 rootfs` 生成，256MiB ext4）

U-Boot 里：

```text
fatload mmc 0:1 0x140000000 kernel_riscv64.bin
fatload mmc 0:1 0x160000000 rootfs.img
go 0x140000000
```

U 盘的话把 `fatload mmc 0:1` 换成 `usb start; load usb 0:1` 即可。

⚠️ 0x140000000 / 0x160000000 是**待确认**的占位地址，来自
`platform.conf`；先跑 3.2 确认它们不与 U-Boot / OpenSBI 重叠。

## 4. 已知缺口 / 下一步

1. **APLIC + IMSIC 外部中断**（`driver/irq/aia.c`）：接上 UART RX、SD、USB
   中断。当前控制台轮询、rootfs 走 ramblk。
2. **>2GiB DRAM**：`mem_layout.h` 的 RAM 窗口目前最多两条（2GiB）。
   要把 8/16/32GiB 全用起来，需要把映射列表改成按 `PLATFORM_MEM_RAM_SIZE`
   展开 N 条（QEMU 也是同一套代码，注意别破坏它）。
3. **Zicbom**：`-march=rv64gc` 没带 `_zicbom`，`rvplatform.h` 会退化成
   `RV_CMO_NONE`。SD/USB 这类 DMA 设备接上之前要按平台补 `-march`。
4. **存储**：UFS（板载）没有驱动；SD 走 `sdblk` 需要先在 1 里补中断。
5. **SMP**：`cpu_startup.c` 走 SBI HSM + `aia_send_ipi()`（SBI IPI），
   第一次先 `SMP=1`，跑通后再 `SMP=8`。

## 5. 串口/工具

- 串口：UART0，**115200 8N1**，3.3V USB-TTL（GND 必须接）。
- vendor Linux 上可以先收集（排障用）：

```sh
cat /proc/device-tree/model; echo
free -h
cat /proc/cmdline
dmesg | head -80
dmesg | grep -iE "opensbi|sbi|ufs|mmc|sdhci|spacemit|aplic|imsic"
cat /proc/iomem | head -40
```
