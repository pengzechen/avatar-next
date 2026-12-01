# SpacemiT K3 移植笔记（k3-riscv64）

状态：**已上板跑通**。内核启动到 busybox shell，`SMP=8` 时 8 核全部在线，
rootfs 从 ramblk 挂载成功；`vmm-run -c 4` 能把 RISC-V guest Linux 跑起来。

## 1. 硬件事实

| 项目 | 值 | 来源 |
| --- | --- | --- |
| 板子 | **SpacemiT K3 CoM260 IFX**（Firefly 载板） | `/proc/device-tree/model` |
| SoC / 核 | SpacemiT K3：**8 × X100（0–7，RVA23，含 H，VLEN=256）+ 8 × A100（8–15，无 H，VLEN=1024）** | upstream k3.dtsi / A100 DT `cpu-ai` |
| DRAM | **0x1_0200_0000..0x2_FFFF_FFFF（8GiB）** | U-Boot `bdinfo` |
| U-Boot 重定位 | 0x2_FDE9_F000；LMB reserved 自 0x2_FBD81_000 起 | `bdinfo` |
| `kernel_addr_r` | **0x1_4000_0000** | `printenv` |
| `fdt_addr_r` | 0x1_3800_0000 | `printenv` |
| UART0（debug） | **0xD4017000**，8250/DW 兼容，`reg-shift=2`，14.7MHz，IRQ 42 | upstream DT / Linux `console=ttyS0` |
| timebase | 24MHz | DT `/cpus/timebase-frequency` |
| 中断控制器 | **AIA：APLIC 0xE0804000 + IMSIC 0xE0400000 —— 没有 PLIC** | Linux dmesg `riscv-aplic` / `riscv-imsic` |
| OpenSBI | 1.6（SBI v2.0：TIME/IPI/RFENCE/HSM/SRST/DBCN 都有） | Linux dmesg |
| 存储 | 板载 UFS（`c0e00000.ufshc`）；SD 是 `mmc 0`，p1 = **ext4** | dmesg / U-Boot `ls mmc 0:1` |
| 看门狗 | **`watchdog@d4014000`，U-Boot 以 60s 超时启动并自己喂** | U-Boot 日志 `WDT: Started ... (60s timeout)` |
| 风扇 | **Sensylink CTF2301（LM63 兼容）@ I2C6，地址 0x4c** | `/sys/class/hwmon/hwmon7`、`/proc/device-tree` |

## 2. 当前实现

| 文件 | 内容 |
| --- | --- |
| `platforms/k3-riscv64/platform.conf` | 内存/设备画像；`kernel.load = 0x140000000` |
| `platforms/k3-riscv64/platform.c` | 复用 `platforms/common/platform_ops.c` |
| `driver/irq/aia.c` | AIA 后端：timer + IPI；APLIC/IMSIC 外部中断 TODO |
| `include/arch/riscv64/mem_layout.h` | 增加 0xC0000000 1GiB MMIO 窗口 |
| `driver/uart/uart_dw.{c,h}` | K3 走 byte 访问；`early_init` 不碰 IER/FCR；THRE 等待有上限 |
| `boot/riscv64/boot.S` | `_start` 第一条补 `fence.i`（U-Boot `go` 不刷 cache） |
| `kernel/task/riscv64/cpu_startup.c` | 用 SBI HSM `hart_get_status` 反查 BSP hart |
| `tools/gen_platform.py` / `mk/toolchain.mk` | 支持 `kernel.load`（RISC-V 物理加载基址） |

构建：

```sh
make PLATFORM=k3-riscv64 LOG=info SMP=8 kernel -j8
make PLATFORM=k3-riscv64 rootfs
ls -l build/k3-riscv64/kernel_riscv64.bin build/k3-riscv64/rootfs-riscv64.img
```

`readelf -h build/k3-riscv64/kernel_riscv64.elf` 的 Entry 必须是
`0x140000000`，与 `kernel.load`、U-Boot 的 `kernel_addr_r` 三者一致。

## 3. 上板启动（不动 UFS 上的原系统）

### 3.1 进 U-Boot 命令行

上电时**按住 `s` 约 10 秒**（串口终端或 USB 键盘）打断 autoboot，得到 `=>`。

### 3.2 把文件放进 SD 卡

SD 卡是 `mmc 0`，p1 是 ext4（板子之前用过的 rootfs）。在板子的 vendor
Linux 里挂载拷进去（也可以把卡插到开发机上拷）：

```sh
mount /dev/mmcblk0p1 /mnt
mkdir -p /mnt/k3
cp kernel_riscv64.bin rootfs-riscv64.img /mnt/k3/
sync && umount /mnt
```

`rootfs-riscv64.img` 是 256MiB 的裸 ext4（**文件**，不是分区镜像）。

### 3.3 看门狗（当前内核启动时关闭）

vendor U-Boot 会用 60s 超时启动 `watchdog@d4014000` 并自己喂狗；`go`
之后没人管的话，60 秒后整机复位（没有 panic，看起来像"自己重启"）。

**当前内核在启动时关闭它**（等价于 U-Boot 的 `wdt stop`）：
`platforms/k3-riscv64/platform.c` 的 `platform_watchdog_init()` 写
`WCR=1` 重装计数器、再写 `WMER(0xB8)=0`。正常启动**不需要**再手动
`wdt stop`，串口会打一行：

```text
[wdt] K3 watchdog disabled (en=0, was 60s from U-Boot)
```

为什么不是 Linux 那种“保留看门狗 + 定时喂”：K3 主域看门狗
（compatible `spacemit,k1,wdt`）和 K1x 的 `spacemit,soc-wdt` 不是同一套
寄存器，K1x 驱动的“解锁 + WCR=1”喂狗序列在 K3 上实测写不进去（计数器
纹丝不动）；K3 的 vendor 驱动源码目前拿不到。等拿到后再改成定时喂。

只有用没有这段代码的**旧内核**时，才需要手动关：

```text
wdt list
wdt dev <列出的设备名>
wdt stop
```

（SoC 的 `watchdog@d4014000` 和 PMIC 的看门狗如果都在，都要 stop。）

### 3.4 启动

```text
load mmc 0:1 0x140000000 /k3/kernel_riscv64.bin
load mmc 0:1 0x160000000 /k3/rootfs-riscv64.img
go 0x140000000
```

预期（`SMP=8` 构建）：

```text
[INFO] ... === Avatar OS Kernel riscv64 build ... ===
[INFO] PMM: base=0x100000000 size=2048MB ...
[INFO] [aia] RISC-V AIA backend: timer/IPI only, APLIC/IMSIC external IRQs TODO
[INFO] [fs] Root filesystem mounted successfully at '/'
[INFO] [cpu] RISC-V BSP hart=0 (a0 hint=1)
[INFO] [cpu] SMP: 8/8 CPU(s) online
[INFO] Preemptive scheduling enabled
/ #
```

进 shell 后 `/bin/reboot` 可以重启（走看门狗复位，回到 U-Boot）；
`/bin/poweroff` 走 SBI SRST SHUTDOWN，尚未验证。

### 3.5 风扇（CTF2301 @ I2C6）

板载风扇不是 SoC PWM，而是 **Sensylink CTF2301**（LM63 兼容的 I2C
风扇/温控芯片），地址 **0x4c**，挂在 **I2C6**（控制器 0xD4018800，
pin7/pin8 = function 6）。vendor Linux 空载时 `PWM_VALUE(0x4C)=60`。

内核在 `platform_board_init()` 里（串口/看门狗之后）完成：

1. GPIO1 IO 电源域 3.3V（APBC ASAR 解锁后写 `0xD401E804`）；
2. pin7/8 pad = `0xD00E`（mux 6 + 上拉 + drive 8）；
3. APBC `0xD4015060`：bit0/1 时钟 + bit2 复位脉冲；
4. `MPMU_ACGR(0xD4051024) |= bit6|bit7`，给 `pll1_d78_31p5` 父时钟开门；
5. 轮询 I2C6（标准模式 100kHz，寄存器时序照搬 U-Boot `k1_i2c.c`）：
   控制器内部 reset → 写 `0x4A=0x20`（手动模式）→ `0x4C=16`（≈6%，静音）；
6. 读回校验，成功打一行：

```text
[fan] CTF2301 @ I2C6: manual PWM=16 (quiet)
```

失败只打 `KLOG_WARN`，不阻塞启动（风扇保持默认全速）。

> ⚠️ 调试这块时最大的坑是**板子没有彻底断电**：CTF2301 常供电，
> warm reset（按复位键 / `reboot`）后 I2C 总线可能停在上一次传输的中间
> 状态，表现为“同样的代码时好时坏”。遇到这种情况先拔电重启，再怀疑驱动。
> 完整调试记录（含 I2C 时序、时钟、pinctrl 的可复用细节）见
> [docs/bugfix/hardware/K3_FAN_I2C_BRINGUP_NOTES.md](../../docs/bugfix/hardware/K3_FAN_I2C_BRINGUP_NOTES.md)。

### 3.6 A100（hart 8–15）

K3 是混合拓扑：0–7 是 X100（有 H、VLEN=256），8–15 是 A100（**没有 H**、
VLEN=1024、带 IME/TCM）。内核用 `SMP=16` 把 16 颗全部拉起，`cpu_id` 与
`hartid` 恒等（0–7 X100，8–15 A100）。

关键点：

- `cpu_t.has_h`：X100 为 true、A100 为 false；次级核 bootstrap 把它同步到
  `g_cpu_has_h[]`，并打印每核 `vlenb`（X100=32 → VLEN=256，A100=128 →
  VLEN=1024）；
- **`hstatus` 保护**：`exception.S`（陷阱返回）和 `switch.S`（首次进用户态）
  里访问 `hstatus` 前先查 `g_cpu_has_h[cpu_id]`，A100 上直接跳过 —— 否则
  A100 一跑用户态就非法指令（实测 `cause=0x2`）。panic 路径里的
  `READ_HSTATUS()` 也做了同样保护；
- 预期日志：

```text
[cpu] cpu1  hart=1  has_h=1 vlenb=32
...
[cpu] cpu8  hart=8  has_h=0 vlenb=128
...
[cpu] SMP: 16/16 CPU(s) online
```

注意 VMM/KVM 相关任务只能跑在 X100（A100 没有 H），后续做执行类调度时
必须把这类任务钉在 0–7。

### 3.7 执行类（X100 / A100 绑核）

用户态写一次 `/proc/set_ai_thread` 把**当前任务**标成 A100 类；之后它
**fork/clone 出来的子任务**在创建时落到 A100（8–15），运行中的任务
**不迁移**。默认类不限制（VMM/RT/控制面留在 X100）。用法：

```sh
echo 1 > /proc/set_ai_thread   # 标记当前进程
ai-test 16                     # 验证：父进程留在 X100，worker 在 8–15
cat /proc/cpuinfo              # 每核 class / has_h / vlenb
```

实现要点（详见 [K3_EXEC_CLASS.md](../../docs/hetero/K3_EXEC_CLASS.md)）：

- `task_t.exec_class` + `sched_pick_class_cpu()`，只在 **fork/clone 创建时**
  选核，不改调度器 enqueue/unblock；
- A100 没有 H：`exception.S`、`switch.S` 的 `arch_switch_to_user` 和
  `arch_fork_resume_user` 三处 `hstatus` 访问都要按 `g_cpu_has_h`
  运行时跳过 —— **最后一处（fork 返回用户态）最容易漏**，漏了就是
  `ls` 这种 fork/exec 才崩；
- 早期 Linux 式 `sched_setaffinity` 运行时迁移已放弃：idle 任务被搬走、
  `on_cpu` 任务改目标核都会在压力下踩栈。

### 3.8 YOLO 识别（musl + ncnn + RVV）

不依赖 glibc / 厂商 EP 的检测 demo：ncnn 静态链接 + YOLOv8n，跑在 A100 上。

```sh
# 构建（需要 Zig 0.13 + ncnn 源码，见 docs/hetero/K3_YOLO.md）
tools/build_yolo_ncnn.sh k3-riscv64
make PLATFORM=k3-riscv64 LOG=info SMP=16 AI_ROOTFS=1 rootfs

# 上板后
/bin/yolo-detect /models/y8n.param /models/y8n.bin /models/bus.ppm 8 10
```

`AI_ROOTFS=1` 会跳过 LTP/guest（省 ~130 MiB），并安装
`/bin/yolo-detect` + `/models/{y8n.param,y8n.bin,bus.ppm}`。

内核侧同时补了 **RVV 用户态上下文**（任务切换点保存/恢复 v0–v31），
否则 ncnn 的 worker 数大于 A100 核数时会互相踩向量寄存器。设计、
输出格式、解码公式、性能基线和排障见
[docs/hetero/K3_YOLO.md](../../docs/hetero/K3_YOLO.md)。

> 目前只用到 RVV；SpacemiT IME / TCM 还没有接进 ncnn。bandwidth/IME
> 是后续把 FPS 往上推的主要手段。

## 4. 移植时踩到的坑

1. **U-Boot 的 `go` 不清 cache 也不执行 `fence.i`**
   （upstream `cmd/boot.c` 的 `do_go_exec` 就是直接 `entry()`；
   RISC-V 的 `flush_dcache_all()` 是空实现）。镜像刚 `load` 完就跳，
   取指可能看到旧内容。`boot.S` 的 `_start` 第一条补 `fence.i` 解决。
2. **`go` 的 `a0` 是 argc，不是 hartid**。RISC-V C ABI 的
   `entry(argc, argv)`；只有 `booti` 才按 Linux 协议传 hartid。
   直接拿 a0 当 hartid 会让 `cpu_bring_up_all()` 去启动 BSP 自己，
   第一次 `hart_start` 就失败，其余核全起不来。
   现在用 SBI HSM 的 `hart_get_status` 反查：当前 hart = STARTED，
   其余 = STOPPED。
3. **UART 走 byte 访问**（地址仍按 reg-shift=2 步进，与 SG2002 同一条
   已验证路径）。THRE 等待加了上限：LSR 万一读不到也不会把第一行日志
   卡死。
4. **`dw_uart_early_init()` 在 K3 上不写 IER/FCR**：写 FCR 的
   `CLEAR_XMIT` 会把 U-Boot 还没发完的 `## Starting application ...`
   和早期打点一起从 FIFO 清掉，串口会正好断在半行上。
5. **看门狗**：内核启动时已关闭（`platform_watchdog_init()`），见 3.3；
   旧内核才需要手动 `wdt stop`。等拿到 K3 的 vendor 驱动后，再改成
   “保留看门狗 + 定时喂”。

## 5. 已知缺口 / 下一步

1. **APLIC + IMSIC 外部中断**（`driver/irq/aia.c`）：接上 UART RX、
   SD、USB 中断。当前控制台轮询、rootfs 走 ramblk。
2. **reboot**：已可用。`/bin/reboot` 调 reboot(2)，K3 上直接走看门狗
   重启序列（vendor OpenSBI 的 SBI SRST COLD_REBOOT 会挂死在 M-mode，
   见 `platform_watchdog_force_reset()`）。`poweroff` 仍走 SBI SRST
   SHUTDOWN，未上板验证（可能同样挂）。
3. **>2GiB DRAM**：`mem_layout.h` 的 RAM 窗口目前最多两条（2GiB）。
   要用满 8GiB，需要按 `PLATFORM_MEM_RAM_SIZE` 展开 N 条 1GiB 窗口。
4. **Zicbom**：`-march=rv64gc` 没带 `_zicbom`，`rvplatform.h` 会退化成
   `RV_CMO_NONE`。SD/USB 这类 DMA 设备接上之前要补 `-march`。
5. **存储**：UFS 没有驱动；SD 走 `sdblk` 需要先在 1 里补中断。
6. **GPIO / I2C / PWM 类驱动**：目前 I2C6 是 `platform.c` 里的轮询实现
   （只服务风扇）。要做成 `driver/i2c/` 等正式驱动、支持中断模式，
   寄存器/时钟/复位/pinctrl 的现成资料见
   [K3_FAN_I2C_BRINGUP_NOTES.md](../../docs/bugfix/hardware/K3_FAN_I2C_BRINGUP_NOTES.md)。

## 6. 串口/工具

- 串口：UART0，**115200 8N1**，3.3V USB-TTL（GND 必须接）。
- vendor Linux 上查硬件：

```sh
cat /proc/device-tree/model; echo
free -h
cat /proc/cmdline
dmesg | grep -iE "opensbi|sbi|ufs|mmc|sdhci|spacemit|aplic|imsic|wdt"
cat /proc/iomem | head -40
```
