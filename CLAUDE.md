# Avatar OS - AI Context

Claude 会自动读取这个文件来了解项目上下文。

## 项目概述

**Avatar OS** 是一个 64 位操作系统内核项目，专注于跨架构支持。

**核心特性**：
- **架构**：AArch64 (ARM 64-bit)、RISC-V 64-bit、x86_64
- **环境**：Freestanding（无标准库）
- **设计**：Linux 内核风格，架构抽象层
- **工具链**：musl 交叉编译

## 快速开始

### 第一步：源码布局（全部随仓库 clone，无 submodule）

**lwext4、FatFs 与 lwIP 都已收编为 first-party**：核心源码分别在
`fs/ext4/lwext4/`（`src/` + `include/`，BSD-3-Clause）、`fs/fat/fatfs/`
（`source/`）和 `net/lwip/`（上游 `src/` + `COPYING`，BSD-3-Clause，
**未修改**）；对应的移植层在 `fs/ext4/port/`、`fs/fat/port/`、
`net/lwip_port/`。dropbear 的 vendored 构建树在
`apps/dropbear-2024.86/`，只有 `dropbearmulti-aarch64` 入库，其余由
`.gitignore` 忽略。
`git clone` 直接就能拿到全部源码，**不需要** `--recurse-submodules`，也没有
`make submodules` 这一步了（那个目标保留着只是为了不让旧脚本报错）。

（历史：lwext4 曾是 submodule，`.gitmodules` 指向上游、父仓库钉的却是我们
fork 的 commit —— 全新 clone 必然失败，且报错指向 `include/fs/vfs.h` 这个
**我们自己的**头文件，极具误导性。后来先改为 `third_party/` 内嵌，现在
lwext4 收编到 `fs/ext4/lwext4/`、lwIP 收编到 `net/lwip/`，
`third_party/` 目录已删除。lwext4 为什么 fork、lwIP 为什么原样内嵌，见各自的
`README.md`。）

lwext4/FatFs/lwIP 的核心代码保持上游风格，**不参与 `make format`**；
只格式化 `fs/ext4/port/`、`fs/fat/port/`、`net/lwip_port/` 和我们的补丁块。

如果构建报 `ext4.h: No such file or directory`（或 lwIP 的头），现在只有一个
原因：**工作树不完整**，重新 clone 即可。`make` 会在编译任何东西之前先拦一道。

### 编译命令

```bash
# 基本编译
make PLATFORM=qemu-virt-aarch64
make PLATFORM=qemu-virt-riscv64
make PLATFORM=qemu-virt-x86_64

# 调试版本（日志+断言）
make PLATFORM=qemu-virt-aarch64 LOG=debug

# 发布版本（零日志开销）
make PLATFORM=qemu-virt-aarch64 LOG=none

# 关掉帧指针（backtrace 会退化成栈扫描，见 docs/basic/BACKTRACE.md）
make PLATFORM=qemu-virt-aarch64 FP=0

# 默认每个文件只打一行 CC/LD/OBJCOPY 摘要；V=1 显示完整命令行
make PLATFORM=qemu-virt-aarch64 V=1 kernel

# 不编虚拟化子系统（kernel/vmm、/dev/vmm；rootfs 不装 guest 与 vmm-run）
# 默认 VMM=1。VMM=0 与 GUEST_LINUX=1 / VMM_TEST=1 互斥（解析期报错），
# 且会自动把 VNPU 降为 0。语义见 mk/config.mk 顶部的 VMM 说明。
make PLATFORM=qemu-virt-aarch64 VMM=0 kernel

# 清理
make PLATFORM=qemu-virt-aarch64 clean

# 帮助
make help
```

> ⚠️ **构建不跟踪头文件依赖**：`-MMD` 生成的 `.d` 没有被 `-include`
> （见 `Makefile` 末尾「头文件依赖」注释）。因此**改过任何 `.h`、或切换 `SMP=` / `LOG=` /
> 其它 CFLAGS 之后，必须先 `make PLATFORM=<p> clean` 再全量重编**，否则会用到
> 布局/配置不一致的旧 `.o`，产生看起来像运行期内存踩踏的"幽灵 bug"。
> 详见 `docs/bugfix/X86_64_SMP_SYSCALL_STACK_BUGFIX.md` 附录一。
>
> ⚠️ **变体标志（`GUEST_LINUX=` / `VMM_TEST=` / `STRING_TEST=` …）同理，而且更坑**：
> `make ... rootfs` 会在**解析期**按当前命令行变体清掉内核对象（但不重编）；
> 紧接着 `run-fs` / `test-*` 这类依赖 `kernel` 的目标会把它重编成**这一次命令里
> 给的变体**。所以「编好 `GUEST_LINUX=1` 的内核 → 不带变体跑 `make ... run-fs`」
> 会把内核悄悄换成非 guest 变体（症状：guest 一个字符都不输出，宿主 busybox
> 直接跑起来）。**正确顺序是同变体：`make PLATFORM=<p> GUEST_LINUX=1 rootfs`
> 之后再 `... GUEST_LINUX=1 kernel`**；起 QEMU 前用
> `strings build/<p>/kernel_*.bin | grep -c 'GUEST_LINUX_BUILD_TAG'`（应为 1）验一下产物
> —— 不能用 KLOG 字符串：`LOG=none` 会把它们全编译掉。

### ⚠️ `test-guest-linux` 必须依赖 `$(ROOTFS_IMG)`

三个架构的 guest 镜像（`/guests/rv64/*`、`/guests/linux/*`、`/guests/x86_64/*`）
都是**打进 rootfs 镜像**、再由 guest_loader 从镜像里读出来的。少了这个依赖，
镜像不存在，QEMU 只报一句

```
-device loader,file=.../rootfs-<arch>.img: Cannot load specified image
```

**看起来像 guest 起不来，其实是文件压根没生成**，很容易查错方向
（见 `Makefile` 里 `test-guest-linux` 上方的注释）。

### 工具链

- AArch64: `aarch64-linux-musl-gcc`
- RISC-V: `riscv64-linux-musl-gcc`
- x86_64: `gcc`

## 项目结构

```
avatar/
├── Makefile              # 构建入口（参数 / 源文件发现 / include）
├── mk/                   # 构建逻辑分片（toolchain/apps/rootfs/qemu/format）
├── tools/                # 生成与构建脚本（含 make_rootfs.sh）
├── CLAUDE.md             # 本文件（AI 上下文）
├── PROJECT_REFERENCE.md  # 详细参考文档
├── include/              # 头文件
│   ├── arch/            # 架构相关头文件
│   │   ├── aarch64/     # AArch64 实现
│   │   ├── riscv64/     # RISC-V 实现
│   │   └── x86_64/      # x86_64 实现
│   ├── types.h          # 基础类型
│   ├── arg.h            # 可变参数
│   ├── arch.h           # 架构检测
│   ├── barrier.h        # 内存屏障
│   ├── cache.h          # 缓存操作
│   ├── spinlock.h       # 自旋锁
│   ├── string.h         # 字符串操作
│   ├── klog.h           # 内核日志
│   ├── list.h           # 双向链表
│   ├── mmio.h           # 内存映射 I/O
│   └── assert.h         # 断言系统
├── lib/                  # 库实现
├── kernel/               # 内核代码
├── net/                  # 网络子系统：lwIP + 移植层 + services/ + demo/（与 fs/ 并列）
├── tests/                # 测试代码
└── docs/                 # 详细文档
```

## 详细文档索引

**Claude，当实现相关功能时，请先阅读对应的文档：**

### 核心系统

- **内存屏障**: `docs/basic/BARRIER.md` - barrier.h。**改设备寄存器 / 页表 / TLB 顺序相关代码前必读**：
  `barrier_data` 是 dmb 强度（只保证顺序），"写完必须确实到达"的场景要用
  `barrier_sync`（dsb 强度），换错会**削弱**同步
- **缓存操作**: `docs/basic/CACHE.md` - cache.h DMA 和 MMIO 缓存管理
- **自旋锁**: `docs/basic/SPINLOCK.md` - spinlock.h。中断状态存**调用点的局部变量**
  （`spin_lock_irqsave(&l, &flags)`），不要存进锁对象 —— `irq_flags` 那个字段
  在 SMP 下会被别的 CPU 覆盖
- **系统调用现状**: `docs/SYSCALL_IMPLEMENTATION.md` - 104 个具名 Linux 入口的
  ⚠️完整/不完整/桩分类，以及裸号兼容项和历史 `SYS_*` ABI。改 syscall 前先看，
  别把“静默返回 0”的桩当成已实现
- **C API 参考（自动生成）**: `docs/api/README.md` - `make apidoc` 扫描
  kernel/driver/fs/lib/boot/platforms/apps/include/tools，从函数定义上方的
  **Doxygen 兼容注释**（也兼容现有中文 `/* */`）生成 `docs/api/index.md`、
  每个子系统一份 `.md`、`api.json` 和可搜索的 `html/index.html`。
  `make apidoc-check` 供 CI 检查提取警告（可加 `--min-coverage` 做覆盖率门禁）。
  改注释约定或 `tools/gen_apidoc.py` 前必读

### 调试和日志

- **内核日志**: `docs/basic/KLOG.md` - klog.h 日志系统、模块控制，以及
  **「该用哪个级别」的规范**（新增/改日志等级前必读）。含：唯一判据、
  三条硬规则（ISR 不得未采样打日志 / INFO 不得进循环体 / 逐字段 dump 一律 DEBUG）、
  必须留在 INFO 的行清单、`_ONCE`/`_SAMPLE` 限流宏。
  > 改 `include/klog.h` 之后**必须 `make clean`** —— 头文件 mtime 不被跟踪，
  > 半新半旧的宏混编出来的日志「看起来完全合理」，但行数和采样都是错的。
- **断言系统**: `docs/basic/ASSERT.md` - assert.h 运行时和编译时断言
- **调用栈回溯**: `docs/basic/BACKTRACE.md` - panic / 内核态异常时打印带函数名的
  调用栈。`kernel/debug/backtrace.c` + `tools/gen_kallsyms.py`。
  改 `.kallsyms` 的段序、`FP=` 开关、或三个 `link.ld` 的段布局前必读 ——
  符号表是**两趟链接**生成的，段序一挪就会出现"镜像正常、但函数名整体错位"
  的假调用栈；构建里的 `gen_kallsyms.py --verify` 专门挡这个，失败了别绕过。
  此外三个架构的**帧布局不同**（RISC-V 的偏移是负的，且叶子函数不保存 `ra`）。
  想亲眼看效果：`make PLATFORM=<p> test-panic` —— 在 ELF 解析路径上故意 panic 一次
- **系统调用追踪**: `docs/basic/KLOG.md`「系统调用追踪」一节。用户态程序崩了先看这里 ——
  `kernel/linux/syscall_trace.c` 有一个**常开**的每 CPU 环形缓冲（512 条/CPU），
  随时 `cat /proc/syscalls` 都能看（不需要重编、不受日志等级影响）；
  SIGSEGV 时的**自动 dump 是 DEBUG 级**（`LOG=debug` 或 `LOG_MODULES=syscall`），
  这是刻意的：用户态段错误是用户程序自己的事，按 WARN/INFO 打会把 LTP 刷成噪声。

### 数据结构和工具

- **网络与 SSH**: `docs/NETWORK.md` - lwIP/virtio-net、静态 192.168.7.0/24、
  QEMU user-net hostfwd（三架构端口 2222/2223/2224）、rootfs 的 `/etc/rcS`
  自动启动 dropbear。改 `net/net.c`、`QEMU_NET_FLAGS`、rootfs sshd
  或 syscall 的 link/utimensat 桩前必读。

- **双向链表**: `docs/basic/LIST_API.md` - list.h Linux 风格链表
- **字符串操作**: `docs/basic/STRING.md` - string.h 字符串和内存操作
- **MMIO**: `docs/basic/MMIO.md` - mmio.h 内存映射 I/O

### 文件系统（VFS / FAT）

- **FAT 双分区挂载**: `docs/fs/FAT_MOUNT.md` - MBR 盘 p1 FAT + p2 ext4：
  `/` 挂 ext4，`/boot` 挂可写 FAT12/16/32（FatFs R0.15）。动
  `fs/init.c` 的 MBR 解析、`fs/vfs/fat_vfs.c`、
  `fs/fat/port/*` 或 `FAT_MOUNT_POINT=` 前必读。要点：
  ① `ext4_mbr_scan()` 只保留 0x83，FAT 分区必须自己解析；
  ② SG2002(sdblk) 写入真正落盘，QEMU/RK3588(ramblk) 只改内存副本；
  ③ FAT 上不能执行 ELF，也没有符号链接/权限位；
  ④ 改 `FAT_MOUNT_POINT` 之后必须 `make clean`。
  回归：`make PLATFORM=qemu-virt-x86_64 ROOTFS_MBR=1 LOG=info test-fat`
- **lwext4 集成**: `docs/LWEXT4.md` - ext2/3/4 的移植层、块设备接口和镜像制作。
  改 `fs/ext4/port/*` 或 `driver/blk/*` 前读；`include/fs/vfs.h` 直接包含 `<ext4.h>`。

### 架构特定

- **AArch64**: `docs/arch/aarch64/NEON_USAGE.md` - NEON 优化
- **AArch64 FP/SIMD 上下文**: `docs/arch/aarch64/FP_SIMD_CONTEXT.md` -
  改 `trap_frame_t` 布局、`boot/aarch64/exception.S`、`kernel/task/aarch64/switch.S`
  或 `include/task/switch.h` 里三处伪帧前必读（含向量表 128 字节槽位预算的坑）
- **x86_64 SYSCALL / per-CPU 栈**: `docs/bugfix/X86_64_SMP_SYSCALL_STACK_BUGFIX.md` -
  改 `cpu_t` 布局或 SYSCALL 入口前必读（含 `%gs:` 偏移的 static_assert 约束与构建陷阱）
- **x86_64 时间基准 / TSC 标定**: `docs/bugfix/X86_64_TIMEBASE_TSC_CALIBRATION_FIX.md` -
  动 `driver/irq/lapic.c` 的频率标定前必读（PIT 只能用 0x43/0x42，**不要用 port 0x61**）

### 中断与上下文切换

**遇到任何中断 / 抢占 / 上下文切换问题，先读这三篇文档，不要凭空推断。**

- **中断屏蔽接口**: `docs/basic/INTERRUPT_MASKING.md` - C 代码统一用
  `include/arch/<arch>/exception_impl.h` 的 `arch_irq_*`（由 exception.h 暴露），
  **不许再写内联汇编**；`.S` 除外

- **中断开关策略**: `docs/INTERRUPT_CONTROL_COMPARISON.md` - AArch64/RISC-V 中断开关的核心约定。关键：中断策略按“EL1 里运行的是谁”区分——EL0 任务的内核侧（syscall/异常）关中断，独立内核线程（含 idle）开中断、可被抢占。含 `task_trampoline` vs `task_trampoline_user` 的分野与代码检查清单。
- **延迟调度机制**: `docs/INTERRUPT_CONTEXT_SWITCH.md` - 为什么不能在 ISR 内切换任务，而是只置 `need_resched`、在异常返回路径（`sched_check_and_yield`）才切换。

- **SMP 任务退出 / 栈复用**: `docs/bugfix/SMP_TASK_EXIT_STACK_REUSE.md` -
  动 `task_exit()`、`task_alloc_slot()` 的栈回收、或 wait4 唤醒顺序前必读。
  症状是内核栈被 `TASK_STACK_MAGIC(0xA5)` 整块刷掉，`sched_dequeue` 里
  `call` 到 `0xa5a5...` 野地址后整机挂死；**只在 SMP>1 复现**（LTP
  `getpid01` 的连续 fork/wait 是回归网）。要点：DEAD 不等于已经切出 CPU；
  回收 pgd / 内核栈 / TCB 之前，必须等 `arch_task_switch` 在**真正换到
  next 的栈和页表之后**置位的 `switch_done`（release store）。Linux 用
  task_struct 引用计数 + RCU 达到同一目的。
- **SMP 抢占重入深度**: `docs/bugfix/SMP_PREEMPT_DEPTH_STRAND_BUGFIX.md` -
  `preempt_schedule_depth` 必须放在 `task_t`（每任务），**不能放 `cpu_t`**：
  它在 `sched_schedule()` 切换出去后延迟到任务被重新调度时才递减，放在
  per-CPU 会被"切走就再也不回来"的任务（典型是 `task_exit()` 里已置
  `TASK_DEAD` 的退出任务）永久占住，此后该核所有 trap 抢占被拒绝，
  表现为整机停摆（`rt-trace`/cyclictest 的 FIFO 任务饿死在 NORMAL 忙循环后）。

### 实时（realtime）

- **用户可配置 RT worker（模板）**: `docs/realtime/RT_TEMPLATES.md` -
  `/dev/rtctl` 的 ioctl ABI、`periodic_io`/`pid`/`watchdog` 模板、运行期
  参数 seqlock 更新、`/proc/rtworkers`、`rtdev` 设备契约
  （`setup/safe_state` 在控制面，`write/read` 在 RT 面且必须无分配/无睡眠）。
  x86_64 用 LAPIC TSC-deadline hrtimer，支持 1ms 周期；aarch64/riscv64
  暂回退到 100Hz tick（10ms 整数倍）。用户态工具 `/bin/rtctl`。
  动 `kernel/rt/*`、`include/rt/rt_worker.h`、`include/rt/rtdev.h`、
  `fs/pseudofs/rtctl_dev.c` 或 `apps/c/rtctl.c` 前必读。
- **RT 事件**: `docs/realtime/RT_EVENTS.md` - `include/task/rt_event.h` 的
  事件位等待队列（any/all/timeout/clear，set 可在 ISR 调用），以及
  `event` 模板的共享页 SPSC 事件环（容量 64、drop-newest、
  `RTW_IOC_POST`/`rtctl post`、`period_ns=0` 无限等待）。
  动 `kernel/rt/rt_event.c`、`include/rt/rt_worker.h` 的 ring ABI、
  `kernel/rt/rt_worker.c` 的 event 分支或 `apps/c/rtctl_abi.h` 前必读。
  门禁：`make -C tests rt-test` 与 `/bin/rt-event-test`（apps suite）。
  用户态演示 `/bin/rt-demo`（event + 1ms 周期 + watchdog + /proc），
  跑法见 `docs/realtime/RT_USER_DEMO.md`。
- **RT 锁**: `docs/realtime/RT_LOCKS.md` - 普通 `mutex` 的 SMP 正确性修正
  （内部自旋锁 + 无丢唤醒），以及 `rt_mutex` 的嵌套 PI 链
  （`pi_priority`/`pi_waiter_prio`/`pi_blocked_on`/`held_rt_mutexes`，
  等待者沿 owner 链传递提升，tick 不抢占被提升的持有者）。
  动 `kernel/task/mutex.c`、`kernel/rt/rt_mutex.c`、
  `sched_set_pi_boost()` 或 `task_t.pi_priority` 前必读；仍不做死锁检测、
  无超时等待、持有者退出不自动释放。门禁：`make -C tests rt-test`
  （SMP=4 验证 mutex 真并发竞争；PI 链场景输出
  `RT PI CHAIN: PASS prio_low=80 prio_mid=80 high_lat=...ns`）。
- **RT throttling（带宽限制）**: `docs/realtime/RT_THROTTLING.md` -
  每 CPU 每个 1s 周期内 RT 类（含 PI 提升）最多 950ms；超出后
  `pick_next()` 暂时跳过整个 RT 队列，让 NORMAL/idle 拿到 CPU。
  记账挂在 `sched_schedule()` 入口与 `sched_tick()` 上，所以 RT 忙循环
  也能被 tick 抢占下去。动 `cpu_t.rt_*`、`rt_throttle_account()`、
  `pick_next()` 或 `sched_tick()` 的 RT 分支前必读。门禁：
  `make -C tests rt-test` 的 `RT THROTTLE TEST: PASS rt_iters=...
  normal_iters=... events=...`；测例会临时安装 `sched_tick`（RT 自测
  窗口默认摘掉了 tick 回调）。
- **架构与基线**: `docs/realtime/ARCHITECTURE.md`、`R0_BASELINE.md`、
  `RT_DEMO_RESULTS.md`（self-IPI 立即抢占前后数据）。
- **cyclictest（绝对 deadline 唤醒延迟）**: `docs/realtime/CYCLICTEST.md` -
  FIFO 80 钉 CPU0 + NORMAL hog，1ms（x86 oneshot）/10ms（tick 回退）周期，
  输出 min/avg/p50/p99/p99.9/max/overrun；属于 `RT_TEST=1`，门禁在
  `tests/suites/rt_test.py`。改 hrtimer/调度/抢占路径后先看这里。
- **RT 测试路线**: `docs/realtime/RT_TEST_ROADMAP.md` - T0–T5 测试路线：
  现有 rt-test/cyclictest 覆盖、测试矩阵、KPI 和推进顺序（裸机延迟实验室
  → 用户态 RT → 重载/虚拟化 → 72h soak → 安全/认证）。后续 RT 测试按此
  文档推进；每次里程碑把结果补进 `CYCLICTEST.md`、`R0_BASELINE.md`、
  `RT_DEMO_RESULTS.md`。

### 虚拟化（VMM / guest）

- **RISC-V guest Linux**: `docs/vmm/RISCV64_GUEST_LINUX.md` - H-extension 下跑
  guest Linux 的整个链路（G-stage / sret 进出 / vPLIC / 16550A / SBI / DTB 布局），
  以及 7 条**移植时真踩过**的坑。**动 `kernel/vmm/riscv64/*`、
  `include/arch/riscv64/hext.h`、`include/vmm/guest_loader.h` 之前必读** ——
  其中第 1 条（binutils 把 hypervisor CSR 符号名静默映射到 VS 级编号，
  编译全绿、运行期才炸）尤其反直觉。该文档 §7 还登记了一个**尚未定性的
  间歇性 guest 用户态 SIGSEGV**。
  **§8 是「同内核多 VM」**（每 VM 一份 G-stage + 按需分页，与 aarch64 同构）。
  动 G-stage 之前必读那里的小节 8.4 —— 第 1 条（**RISC-V 的 PTE 存的是
  PPN，`pte & ~0xFFF` 拿到的是 `pa>>2`**，与 ARM 的 LPAE 正相反）会让宿主
  从错误的物理页取指、并满屏 `PMM: invalid free address`，两个症状都不指向
  "翻译错了"。
  **§9 是「多 vCPU」**（SBI HSM/IPI/RFENCE，1/2/4/8/12，宿主核可少于 guest
  核）。动 `hext_run.c` 的 SBI/IPI/WFI 或 vPLIC 的 pending 语义前必读
  `docs/vmm/MULTI_VCPU.md` §5.6。超分配置依赖两件事：guest 镜像是
  `CONFIG_PREEMPT=y`（`imgs/guests/rv64/linux.bin`），且 `guest_loader.c`
  在超分时自动加 `clocksource=jiffies` 跳过 guest 的时钟源切换
  `stop_machine`。门禁：`VCPUS=4 tools/vmm_helper_regress.sh riscv64 1 2
  --restart`、`VCPUS=8 ... riscv64 1 2`、`tools/vmm_multivm_regress.sh
  riscv64 2`。
- **x86_64 guest Linux（已跑通到 shell）**: `docs/vmm/X86_GUEST_LINUX.md` ——
  VMX/EPT + vLAPIC + IO-APIC/PIT/PIC 桩 + PIO 串口，guest Linux 6.2.15
  已能启动到**交互式 busybox shell**（`make PLATFORM=qemu-virt-x86_64
  LOG=warn SMP=1 test-guest-linux`，stdin 直通 guest 串口）。
  该文档 §9 是「最后一公里」的 6 个 bug —— **每个都症状在 guest 侧、
  根因在 VMM 侧，而且表现都像另一个问题**（MMIO 解码拿 guest RIP 当物理地址、
  CPUID 0x15/0x16 报 0 掉进 PIT 死循环、STI 影子挡住中断注入、
  `MSR_FS_BASE` 漏写 `GUEST_BASE_FS` 导致 userspace 段错误…）。
  改 `kernel/vmm/x86_64/*` 前必读。
  **§11 是「同内核多 VM」**（每 VM 一份 EPT + 按需分页，与 aarch64/riscv 同构）。
  动 EPT 或 `guest_loader` 的宿主侧写内存路径之前必读那里的小节 11.3 ——
  两条**都不报错、只是数据错位**的坑：`guest_loader_gpa_ptr()` 在新映射那条路上
  漏了页内偏移（页对齐顺序装载时看不出来，MP 表这种非页对齐的一次性写入就中招），
  以及别对它的返回值做跨页指针算术（identity 时代成立，按需分页之后不成立）。
  **§12 是「多 vCPU」（x86 SMP guest，1..12，宿主核可少于 guest 核）**：
  MP 表 / ICR INIT-SIPI / AP 实模式 VMCS / vLAPIC IPI / 按 guest 执行时间计时的
  vLAPIC 定时器。动 `vlapic.c` 的定时器、`vmcs_init_guest` 的实模式分支或
  `vmm_vcpu_start()` 前必读 —— 「定时器不能用墙钟」「实模式 CR0 必须带 NE」
  两个坑都只在多核 / 宿主超售时现形（症状都在 guest 的 CPU bring-up 握手上）。
  **回归门禁（三条路各一个，别只跑一个）**：
  - **直启 + SMP=1**：`tools/boot_regress.sh [次数]` —— 连续启动 N 次、每次都要出
    `~ #`（§9.9 那个间歇性卡死就是它抓出来的，修复后 500/500 通过）。
  - **helper + 多核**：`tools/vmm_helper_regress.sh <arch> [次数] [smp] [--restart]` ——
    `run-net` 起宿主 shell 再敲 `/bin/vmm-run`；`--restart` 额外验证「Ctrl+T k 停掉
    之后还能再启动」。**SMP>1 下的坑几乎都只在这条路上出现**（VM setup 跑在 helper
    的核上、vCPU 钉在另一颗核上），根因清单见 `docs/bugfix/SMP_HELPER_MODE_BUGFIX.md`
    与 `docs/vmm/X86_GUEST_LINUX.md` §9.10~§9.12。多 vCPU 追加
    `VCPUS=4 tools/vmm_helper_regress.sh x86_64 [N] 2 --restart`（超售路径）
    与 `VCPUS=12 ... 4`（>8 核走 physflat）。
  - **多 VM**：`tools/vmm_multivm_regress.sh <arch> [smp]` —— `vmm-run` 起 vm1 →
    `Ctrl+T d`（0x14 0x64）detach → `vmm-run -n` 新建 vm2，要求两个 guest 各自跑到
    `uname`、宿主侧留下两个 `vcpu0 task created`。改 VM 池 / 设备 per-VM 化 /
    stage-2（G-stage）之后必须跑这条 —— 单 VM 的门禁**测不出**这类回归。
- **两种运行模式、`/dev/vmm` 协议、控制台按键（Ctrl+T 前缀）与 `-a/-l/-k`**:
  `docs/vmm/GUEST_CONSOLE.md`。**动 `apps/c/vmm_run.c` 或
  `fs/pseudofs/vmm_dev.c` 前必读** —— 里面有三条反直觉的约定：
  会话 owner 守卫（纯查询不能停 VM）、`console_owned` 是"归 helper"而不是
  "谁是前台"、以及 helper 收到 EPOLLHUP 必须收尾（否则原地死循环且退不出来）。
- **裸跑 guest 作基线对照**: `docs/vmm/GUEST_NATIVE_QEMU.md`
- **RK3588 NPU 透传给 aarch64 guest**: `docs/vmm/AARCH64_GUEST_NPU.md` ——
  在 guest Linux 里跑 YOLOv8。**动 `kernel/vmm/vdev/npu/*`、
  `include/vmm/vmm_vnpu.h`、`include/vmm/guest_loader.h` 的
  `GUEST_LINUX_INITRD_*` / `GUEST_LINUX_NPU_DMA_*`、或
  `tools/make_npu_rootfs.sh` 之前必读**。三条反直觉约定：
  ① NPU 寄存器走 MMIO **转发**（不是 stage-2 直通），所以那段窗口在 stage-2 里
  **必须保持无映射**；② NPU 是无 IOMMU 的物理设备，DMA 窗口必须 IPA==PA，
  且 **guest DTS / guest_loader.h / platform.conf 三处地址必须一致**；
  ③ guest 中断由 VMM **轮询** `INT_STATUS` 注入，**不许**装宿主 ISR
  （宿主会抢先把 guest 的中断 ack 掉，且电平线会把宿主机卡死在 ISR 里）。
  另外 initrd 只有 16 MiB 可用（`0x78000000..0x79000000`，上面是 NPU 窗口、
  下面是内核自挑的 CMA），超了会在加载前被拒。

**使用方式**: 用 Read tool 读取文档，了解 API 和最佳实践后再实现。

## 已实现模块

### 基础设施
- ✅ 类型系统 (types.h) - 整数、指针、对齐宏
- ✅ 可变参数 (arg.h) - va_list 支持
- ✅ 架构检测 (arch.h) - 编译时架构识别

### 内存和同步
- ✅ 内存屏障 (barrier.h) - 编译器/CPU 屏障
- ✅ 缓存操作 (cache.h) - clean/invalidate
- ✅ 自旋锁 (spinlock.h) - 包含 IRQ 变体

### 工具库
- ✅ 字符串操作 (string.h) - strlen, strcmp, memcpy 等
- ✅ 双向链表 (list.h) - Linux 内核风格
- ✅ 内存映射 I/O (mmio.h) - 带屏障的设备访问

### 调试支持
- ✅ 内核日志 (klog.h) - 级别和模块控制
- ✅ 断言系统 (assert.h) - 运行时和编译时

## 关键设计原则

### 1. 内联优先
**所有头文件函数必须是 `static inline`**，避免链接错误。

```c
// ✅ 正确
static inline void operation(void) { }

// ❌ 错误
extern void operation(void);
```

### 2. 架构抽象模式
统一接口 + 架构特化实现：

```c
/* module.h */
#include "arch.h"
static inline void operation(void);

#if defined(__aarch64__)
    #include "arch/aarch64/module_impl.h"
#elif defined(__x86_64__)
    #include "arch/x86_64/module_impl.h"
#elif defined(__riscv)
    #include "arch/riscv64/module_impl.h"
#endif
```

### 3. 类型安全
使用 `__typeof__` 实现类型安全的宏：

```c
#define MIN(a, b) __extension__ ({            \
    __typeof__(a) _a = (a);                   \
    __typeof__(b) _b = (b);                   \
    _a < _b ? _a : _b;                        \
})
```

### 4. 集成日志
使用 klog 进行错误和调试输出。**等级怎么选见 `docs/basic/KLOG.md`「该用哪个级别」**，
一句话判据：*这条信息，在一次正常且成功的启动里，值不值得占用人类一行注意力？*

```c
/* 值得 -> INFO；排障才要的细节 -> DEBUG + 模块标签 */
KLOG_ERROR("Critical error: %s\n", msg);
KLOG_INFO("sensor up: %d Hz\n", rate);
KLOG_DEBUG("Value: %d\n", value);
KLOG_UART("UART init\n");                       /* == KLOG_MODULE_DEBUG(LOG_MODULE_UART, ...) */

/* 高频且持续（ISR / 每包 / 每目录项）—— 必须限流，不许裸 KLOG_* */
KLOG_WARN_SAMPLE("[plic] unhandled irq=%u hit#%u\n", irq, _klog_seq_);
KLOG_WARN_ONCE("[syscall] open('%s') not implemented\n", path);
```

> 所有宏都**不**自动补 `\n`；漏写会和下一行粘在一起。

### 5. 内存安全
同步和 I/O 操作集成内存屏障：

```c
// MMIO 自动包含屏障
mmio_write32(addr, value);  // 包含释放屏障

// Spinlock 使用 acquire/release
spin_lock(&lock);  // 获取屏障
spin_unlock(&lock);  // 释放屏障
```

## 给 Claude 的重要提示

### 实现新功能时

1. **先阅读文档** - 用 Read tool 读取 `docs/` 中的相关文档
2. **遵循模式** - 查看现有模块的实现方式
3. **三个架构** - 必须支持 AArch64、RISC-V、x86_64
4. **使用 klog** - 集成日志输出
5. **测试编译** - 测试所有三个架构

### 常见错误避免

```c
// ❌ 不要这样做
extern void helper(void);  // 多重定义错误

// ✅ 应该这样
static inline void helper(void) { }

// ❌ 不要在头文件中实现复杂函数
// ✅ 复杂函数放在 lib/ 中，声明用 extern
```

### 架构特定实现

参考现有实现：
- `include/arch/aarch64/*_impl.h` - AArch64 内联汇编
- `include/arch/riscv64/*_impl.h` - RISC-V 内联汇编
- `include/arch/x86_64/*_impl.h` - x86_64 内联汇编

### 平台层依赖

需要平台层提供的函数：

```c
// UART 输出（klog 使用）
void uart_putchar(char c);
void uart_putstr(const char *str);

// Panic 处理（assert 使用）
void platform_panic(void);
```

## 未来工作方向

可能需要实现的模块（优先级未排序）：

- 内存管理（MMU、页表、分配器）
- 中断处理（IDT、IRQ 控制器）
- 任务调度（进程、线程）
- 设备驱动框架
- 系统调用接口
- 文件系统
- 网络栈

## 相关资源

- **详细参考**: `PROJECT_REFERENCE.md` - 完整的技术文档
- **项目文档**: `docs/` - 各模块详细说明

---

**版本**: 1.0
**更新**: 2025-01-02
**项目**: Avatar OS


**规则**：今后所有跨平台 C 代码中的架构判断，一律 `#include "arch.h"` 后使用 `#if ARCH_X86_64` / `#if ARCH_AARCH64` / `#if ARCH_RISCV64`。

**规则（用户指针）**：syscall 里拿到来自 `regs[]` 的指针，**一律经
`copy_to_user_bytes()` / `copy_from_user_bytes()` / `copy_string_from_user()` 访问，
禁止裸解引用**（如 `*(int *)regs[1] = ...`、`memset((void *)regs[1], ...)`）。
这些接口内部用 `user_range_ok()` 校验；裸解引用时用户传一个非法地址
（例如 `(void*)-1`）就会让内核态写到坏地址 → #PF → 异常处理的 `while(1) hlt`
→ **整机挂死**。这是 LTP 实测出来的：
`kernel/linux/fs/ioctl.c`、`kernel/linux/fs/pty.c`、`kernel/linux/core/proc_lifecycle.c`
（`wait_handler`）、`kernel/linux/syscall.c`（`getrlimit`/`getrusage`）都踩过一遍。
新增 syscall 时请顺带检查这一条 —— 详见 `tests/ltp/testcases.list` 文件头。

已进行更改。


启动带文件系统内核
# 1. 编译内核
make PLATFORM=qemu-virt-x86_64 kernel

# 2. 创建 ext4 rootfs 镜像（需要 Host 安装 e2fsprogs）
make PLATFORM=qemu-virt-x86_64 rootfs

# 3. 向镜像写入内容（可选）
sudo mount -o loop build/rootfs.img /mnt/tmp
sudo mkdir -p /mnt/tmp/etc
sudo echo "Avatar OS" | sudo tee /mnt/tmp/etc/hostname
sudo umount /mnt/tmp

# 4. 启动 QEMU（自动用 -device loader 加载镜像到对应物理地址）
make PLATFORM=qemu-virt-x86_64 run-fs
