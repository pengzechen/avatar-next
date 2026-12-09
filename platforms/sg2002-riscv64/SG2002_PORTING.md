# SG2002 移植笔记（sg2002-riscv64）

本文记录在 **SG2002** 上复用 `sg2002-riscv64` 平台跑起 Avatar OS 的过程，实测板为
**Milk-V Duo S**。
只想把板子跑起来，看 [SG2002_QUICKSTART.md](SG2002_QUICKSTART.md)；本文讲的是为什么
是这样、以及踩过哪些坑。

现有的 `sg2002-riscv64` 平台配置（`platform.conf` + DTS）是为 **LicheeRV Nano** 准备的，
两者是同 SoC（SG2002）不同板。本文的重点就是这份板级差异，以及从 SD 卡启动到
`/ #` 过程中踩到的每一个坑。

约束：**不修改 Boot ROM / FSBL / OpenSBI / U-Boot**，全部复用官方固件。

---

## 硬件概览

| 项目 | 描述 |
|------|------|
| SoC | SG2002 / CV181xh |
| CPU | 1× T-Head C906（RV64GCV，单核），无 H 扩展 |
| 架构 | RISC-V 64，S 模式运行，M 模式由 OpenSBI 占用 |
| RAM | 512 MiB DDR3 |
| 存储 | SD 卡（**无 SPI flash**，卡是唯一启动介质） |
| UART | DesignWare UART0，物理地址 `0x04140000`，`reg_shift=2` |
| 中断控制器 | PLIC `0x70000000`；CLINT `0x74000000` |
| 固件 | 官方 `fip.bin`，`FSBL Jb2829:g6b03c2762:2025-05-30T14:51:40+08:00` |
| 启动 | SD 卡 p1 → `fip.bin` → U-Boot → FIT `boot.sd` |

## 与 LicheeRV Nano 的差异

| 项目 | LicheeRV Nano（现有配置） | Milk-V Duo S |
|------|--------------------------|--------------|
| DRAM | 256 MB | **512 MB** |
| DTS 的 `memory` 节点 | `<0x00 0x80000000 0x00 0xfe00000>`（254 MiB） | 未提供（复用前者） |
| `platform.conf` 的 `memory.ram.size` | `0x10000000`（256 MB） | **沿用 256 MB**，只用了一半 |
| 片上外设（UART / PLIC / CLINT / TPU） | 地址相同 | 地址相同 |

> **结论：现有 `platform.conf` 和 DTS 可以直接复用，能正常启动到 `/ #`，
> 但内核只管理低 256 MB 中的 254 MB，高一半未使用。**
>
> FSBL 把小核 RTOS 镜像放在 `0x9FE00000`（= DRAM 顶端 510 MiB 处），这块地不归内核管。

---

## 平台配置

构建命令：

```bash
make PLATFORM=sg2002-riscv64 VMM=0 -j$(nproc) kernel
```

用仓库默认的 `riscv64-linux-musl-` 工具链（[musl.cc](https://musl.cc/riscv64-linux-musl-cross.tgz)
的 `riscv64-linux-musl-cross`，实测 **GCC 11.2.1 + binutils 2.37**），**不需要任何覆盖参数**。

- `VMM=0`：C906 无 H 扩展
- shell 不是 C/POSIX locale 时，可能在 `check-lwext4-wrap` 中止（见 Bug 2），加 `LC_ALL=C` 前缀
- 用发行版自带的 `riscv64-linux-gnu-gcc`（GCC 15.x）也能编，但要额外绕两个坑（见「工具链注意事项」）——那两个只是让更新的工具链也能过，**不是推荐做法**

实测产物：`kernel_riscv64.bin` **596,058 字节**，`Entry point address: 0x80200000`。

内存布局：

| 区段 | 物理地址 | 说明 |
|------|----------|------|
| OpenSBI | `0x80000000–0x801FFFFF` | PMP 保护，S 模式访问会触发 access fault |
| 内核 | `0x80200000` 起 | FIT 的 `load` / `entry` 都是这个值 |
| 可用 RAM | `0x80000000–0x8FFFFFFF` | `platform.conf` 声明 256 MB（见「与 LicheeRV Nano 的差异」） |
| 小核 RTOS | `0x9FE00000` | 512 MB 板上的实际位置，内核不可触碰 |
| MMIO | `0x00000000` / `0x40000000` / `0xC0000000` | 三个 1 GiB 恒等映射窗口 |

主要 MMIO：

| 设备 | 物理地址 | 说明 |
|------|----------|------|
| UART0 | `0x04140000` | `reg_shift=2`；`uart.irq` 与设备树不一致，见「已知问题」 |
| 以太网 MAC | `0x04070000` | DWMAC，PLIC 源 31 |
| SD 卡控制器 | `0x04310000` | U-Boot 里叫 `cv-sd@4310000`，`mmc0` |
| WiFi SDIO | `0x04320000` | U-Boot 里叫 `wifi-sd@4320000`，`mmc1`（无驱动） |
| PLIC | `0x70000000` | |
| CLINT | `0x74000000` | |
| TPU | `0x0C100000` / `0x0C101000` | TDMA / TIU |

---

## 工具链注意事项

仓库默认工具链是 `riscv64-linux-musl-`（[musl.cc](https://musl.cc/riscv64-linux-musl-cross.tgz) 的
`riscv64-linux-musl-cross`，实测 **GCC 11.2.1 + binutils 2.37**）。
**下面两个现象都只在换用其它工具链时出现，不是仓库的问题；用默认工具链即可避免。**

### 1. 改用发行版 glibc 工具链（GCC 15.x）后编不过 lwext4

**现象**：不用仓库默认的 musl 工具链，改用 `riscv64-linux-gnu-gcc`（本机 15.2.0），
`fs/ext4/lwext4/` 里报：

```text
error: implicit declaration of function 'memset'
error: passing argument 1 of ... from incompatible pointer type
error: initialization of ... [-Werror=int-conversion]
```

**修复**：用仓库默认的 `riscv64-linux-musl-gcc`（GCC 11.2.1）就不会报。

确实要用 glibc 工具链时，可以临时加：

```sh
CC="riscv64-linux-gnu-gcc -Wno-error=implicit-function-declaration \
    -Wno-error=incompatible-pointer-types -Wno-error=int-conversion"
```

内核是 `-nostdinc -ffreestanding -nostdlib`，不链接任何 C 库，所以 glibc 工具链也能编出可用内核。

### 2. 用较新的 binutils 时 `gen_kallsyms: 符号表已错位`

**现象**：用发行版 glibc 工具链（binutils 2.46）时，内核编到最后一步校验失败：

```text
gen_kallsyms: 符号表已错位
```

**修复**：用仓库默认的 `riscv64-linux-musl-`（binutils 2.37）不出现这个问题。

必须用较新 binutils 时，在 `mk/toolchain.mk` 的 riscv64 分支加一行：

```make
LDFLAGS += -Wl,--no-relax
```

加上后 `--verify` 通过，代价是关闭链接松弛、代码略大。

---

## 启动链

```text
Boot ROM
  └─ 读 p1 根目录的 fip.bin（魔数 CVBL01）→ FSBL（SRAM，初始化 DDR）
       └─ 装载三个组件 → 跳 0x80000000
            └─ OpenSBI（M 模式）→ mret → U-Boot @ 0x80200020（S 模式）
                 └─ 读 p1 的 boot.sd（FIT）→ 内核 @ 0x80200000
                      └─ sdblk 扫 MBR → 第一个 ext4 分区当 /
```

`fip.bin`（492032 字节）是容器：`CVBL01` 头 + 偏移 `0xa600` 处的 `CVLD02` 组件目录。
实测三条，字段与 FSBL 日志逐字对应：

| 组件 | 文件偏移 | 长度 | 装载地址 | FSBL 日志里的名字 |
|------|---------:|-----:|---------|------------------|
| C906L 小核 RTOS | `0xb600` | `0x13200` | `0x9fe00000` | `C906L image` |
| monitor（OpenSBI） | `0x1e800` | `0x1c800` | `0x80000000` | `monitor` |
| loader_2nd（U-Boot） | `0x3b000` | `0x3d200` | `0x80200000` | `loader_2nd` |

> 想知道某个组件是什么，**grep `fip.bin` 里的错误字符串**比猜可靠：
> `No C906L image.`、`monitor_runaddr`、`loader_2nd_cksum` 都明文躺在里面。

### 三条硬约束

| 约束 | 出处 | 违反后 |
|------|------|--------|
| p1 根目录必须有 `fip.bin` | Boot ROM | 串口无任何输出，红灯常亮 |
| `boot.sd` 必须是 FIT，kernel 的 `load`/`entry` = `0x80200000` | U-Boot `bootcmd` | `Verifying Hash Integrity ... FAIL` |
| 卡上必须是 **MBR**，第一个 ext4 分区是 rootfs | `driver/blk/sdblk.c` → `block_register_root_mbr()` | `[fs] this platform expects an MBR partition table` |

`0x80200000` 是推导出来的：`RAM 基址 0x80000000 + OpenSBI 保留区 0x200000`，
且 2 MB 对齐（Sv39 大页粒度）。

### 分区与打包

卡的分区布局与造卡命令见 [SG2002_QUICKSTART.md](SG2002_QUICKSTART.md) 第 2 节；
`boot.sd` 的打包见下一节。

布局细节（p1 起始扇区、p2 占位）是本次实测可行的组合，没有额外含义；
真正有约束力的只有上面那三条。

---

## 打包 `boot.sd`

先确认内核的入口地址：

```sh
$ file build/sg2002-riscv64/kernel_riscv64.bin
... Entry point address: 0x80200000
```

必须是 `0x80200000`。否则 FIT 里的 `entry` 和内核实际链接地址不一致，跳过去就是野地址。

内核不自己生成设备树，DTB 从官方 `boot.sd` 里取一份：

```sh
# 1. 取 DTB
dumpimage -T flat_dt -p 2 -o board.dtb 官方boot.sd

# 2. 压缩内核
lzma -9 -c build/sg2002-riscv64/kernel_riscv64.bin > kernel.lzma

# 3. 打包
mkimage -f avatar.its boot.sd
```

`avatar.its` 与 `kernel.lzma`、`board.dtb` 放在同一目录：

```dts
/dts-v1/;
/ {
    description = "Avatar OS kernel for SG2002";
    #address-cells = <1>;

    images {
        kernel-1 {
            description = "avatar kernel";
            data = /incbin/("kernel.lzma");
            type = "kernel";
            arch = "riscv";
            os = "linux";
            compression = "lzma";
            load = <0x80200000>;
            entry = <0x80200000>;
            hash-2 { algo = "crc32"; };
        };
        fdt-sg2000_milkv_duos_musl_riscv64_sd {
            description = "cvitek device tree";
            data = /incbin/("board.dtb");
            type = "flat_dt";
            arch = "riscv";
            compression = "none";
            hash-1 { algo = "sha256"; };
        };
    };

    configurations {
        default = "config-sg2000_milkv_duos_musl_riscv64_sd";
        config-sg2000_milkv_duos_musl_riscv64_sd {
            kernel = "kernel-1";
            fdt = "fdt-sg2000_milkv_duos_musl_riscv64_sd";
        };
    };
};
```

打包后确认：

```sh
$ dumpimage -l boot.sd
 Image 0 (kernel-1)
  Description:  avatar kernel
  Data Size:    <解压前的字节数>
  Load Address: 0x80200000
  Entry Point:  0x80200000
```

`mkimage -f` 内部调用 `dtc`，没装会报 `sh: 1: dtc: not found`。
配置/节点名（`config-sg2000_...`、`fdt-sg2000_...`）要和官方一致。

---

## 移植过程与 Bug 记录

### Bug 1：仓库文档里的 `fatload rootfs.img` 流程已失效

**现象**：照 `imgs/readme.md` 里那条命令做，内核起来后挂不上根：

```text
[fs] this platform expects an MBR partition table
```

**根因**：那条命令是 ramblk 时代的用法 —— rootfs 镜像 `fatload` 到 `0x89000000`，
内核从内存读。现在 `platform.conf` 是 `block = { driver = "sdblk" }`，而 `sdblk.c`
注册的是 `block_register_root_mbr()`：rootfs 从 SD 卡 **MBR 的第一个 ext4 分区**挂载。

`platform.conf` 里的 `memory.rootfs = { base = 0x89000000, size = 0x04000000 }`
也是那个时代的遗留字段，sdblk 不读它。

**修复**：按 [SG2002_QUICKSTART.md](SG2002_QUICKSTART.md) 第 2 节造卡，不使用 `fatload`。

### Bug 2：非 C locale 下构建直接中止

**现象**：

```text
comm: file 2 is not in sorted order
```

`tools/check_lwext4_wraps.sh` 失败，构建中止。

**根因**：该脚本用 `comm` 比对符号表，`comm` 依赖 locale 的排序规则；非 C locale
（中文、日文环境）下两份输入不按同一顺序排，`comm` 直接报错。

**修复**：`LC_ALL=C make ...`。

### Bug 3：`boot.sd` 必须是 FIT，`load`/`entry` 必须等于链接地址

**现象**：`boot.sd` 格式不对时 U-Boot 报 `Verifying Hash Integrity ... FAIL`。

**根因**：U-Boot 按 FIT 加载内核（启动日志里是 `## Loading kernel from FIT Image`）。
FIT 里真正起作用的是两个字段：`load`（数据放到哪）和 `entry`（从哪开始执行）。
内核是**非 PIE**，只能在链接地址运行，所以两者必须等于内核链接基址 `0x80200000`。

**修复**：用 `mkimage -f` 打包，见本文「打包 `boot.sd`」一节。

入口参数也要一并确认：`go` 走 RISC-V C ABI（`a0` 是 `argc`、`a1` 是 `argv`），
只有 `bootm`/`booti` 才按 Linux 启动协议传 `a0 = hartid`、`a1 = DTB`。

### Bug 4：DTB 只能从官方 `boot.sd` 取

**现象**：缺 DTB 或使用自己生成的 DTB 时，U-Boot 校验或启动失败。

**根因**：内核不自己生成设备树；U-Boot 会把 FIT 里的 DTB 摆到内存里
（本次为 `0x9425c000`），按 Linux 启动协议放在 `a1` 里交付给内核。

实测这个内核**并不解析 DTB**：`boot/riscv64/boot.S` 里 `a1` 从未被读取，
仓库里也没有 `libfdt`/`device_tree` 相关代码，所有硬件地址硬编码在
`platform.conf`；`0x9425c000` 甚至落在内核内存管理器认的范围
（`0x80000000 + 256MB`）之外。DTB 存在的意义只是满足 U-Boot 的装载流程。

**修复**：

```sh
dumpimage -T flat_dt -p 2 -o board.dtb boot.sd.orig
```

### Bug 5：卡上必须有 MBR，且第一个 ext4 分区是 rootfs

**现象**：GPT 卡、或 ext4 不是第一个分区时：

```text
[fs] this platform expects an MBR partition table
[fs] no ext4 partition found
```

**根因**：`fs_init_mbr()` 只解析 MBR，并取**第一个** `0x83` 分区当根；同时把第一个
FAT 分区挂到 `/boot`。

**修复**：按 [SG2002_QUICKSTART.md](SG2002_QUICKSTART.md) 第 2 节造 MBR 卡。

### Bug 6：串口"只出不进"

**现象**：能看到全部日志、能看到 `/ #`，但敲字没有任何反应。

**根因**（两个独立原因，容易只查到一半）：

1. **在 `cat /dev/ttyUSB0 | tee log` 的窗口里敲字。** 那个管道只收不发，
   键盘输入根本没往板子送。
2. **RX 引脚接触不良。** 表现为 U-Boot 反复自回声：
   `soph# U-Boot 2021.10 ...` + `Unknown command 'U-Boot'` 上千次 ——
   这是 RX 浮空被串扰，不是回环。

**修复**：换真正的交互终端（如 `picocom`）；检查 TXD/RXD 接线与接触。

定位手段：在能跑官方系统的卡上 `cat /proc/tty/driver/serial`，敲字看 `rx:` 计数
涨不涨 —— 涨了说明硬件没问题，问题在终端或内核输入路径。

### Bug 7：以太网的 `link mode = 100M FD` 是假象

**现象**：

```text
[WARN] [cvitek-eth] link still DOWN after AN timeout, continuing (bmcr=0x3100 bmsr=0x79c9 lpa=0x41e1)
[INFO] [cvitek-eth] link mode = 100M FD (anar=0x01e1 lpa=0x41e1)
[INFO] [cvitek-eth] initialized OK
```

**根因**：`bmsr = 0x79c9` 的 bit2（Link Status）和 bit5（Auto-Negotiation Complete）
都是 0 —— 没有链路。但驱动并不因此停下，而是继续用 `anar & lpa` 推速率/双工：
`0x01e1 & 0x41e1 = 0x01e1`，其中 bit6 是 100BASE-TX 全双工，于是打印 "100M FD"。

**修复**：以太网这边无需修复 —— 插上网线，`bmsr` 的 bit2 就会置位。

判断链路要看 `bmsr` 的 bit2，不要看 `link mode` 那行派生结论。

> 这条只说明**有线**链路的状态。板载 WiFi 走 SDIO（`wifi-sd@4320000`），
> 硬件在、仓库没有驱动，所以在这个内核上联网只能走网线 —— 不是板子没网卡，
> 见「已知问题」。

---

## 已知问题

| 问题 | 原因 | 状态 |
|------|------|------|
| 内核只用 256 MB（板子 512 MB） | `platform.conf` 沿用 LicheeRV Nano 的值 | 未解决。`0x9FE00000` 上是小核 RTOS 镜像 |
| rootfs 实际只读 | 这张卡上写盘失败（官方内核挂载时写超级块出错），原因未定位 | 改文件、存东西都不行 |
| `uart.irq = 0` 与设备树不一致 | DTS 里 `serial@04140000` 是 `interrupts = <0x2c 0x04>`（44），`platform.conf` 写的是 0 | 不发作：UART 中断路径未启用（`dw_uart_initialized = true` 被注释），靠 `serial_rx_ready()`+`serial_getc()` 轮询兜着。启用中断前必须先修 |
| `SMP: 1/1` | 单核；且 OpenSBI 报 `Platform HSM Device: ---`（无 HSM 扩展） | 非缺陷 |
| WiFi 不可用 | 板载 WiFi 走 SDIO：DTS 里有 `wifi-sd@4320000`（`compatible = "cvitek,cv181x-sdio"`）和 `wifi_pin`；仓库只有以太网驱动（`driver/eth/cvitek_eth.c`），没有 SDIO 功能层（`CMD52`/`CMD53`） | **硬件在，驱动未实现** |
| RT 只有 10 ms tick | riscv64 仍回退到 100 Hz tick | 未实现 1 ms hrtimer |
