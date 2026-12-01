# K3 执行类（X100 / A100 绑核）设计

- 状态：Implemented v0.1（`k3-ai` 分支）
- 平台：SpacemiT K3（8×X100 + 8×A100）
- 相关：[异构 AI 设计草案](HETEROGENEOUS_AI_DESIGN.md)、
  [K3 移植说明](../../platforms/k3-riscv64/K3_PORTING.md)

---

## 1. 为什么需要执行类

K3 的 16 个 RISC-V 核不是同质的：

| | 0–7（X100） | 8–15（A100） |
| --- | --- | --- |
| ISA | `rv64imafdcvh`（有 H） | `rv64imafdcv`（**无 H**） |
| VLEN | 256（vlenb=32） | **1024**（vlenb=128） |
| 角色 | 控制、RT、VMM | AI 计算 |

两件事决定了“绑核”是必要的：

1. **A100 没有 H 扩展**：任何碰 `hstatus` 的内核路径在 A100 上都是非法指令。
   VMM/KVM 类任务只能留在 X100。
2. **VLEN 不同**：向量状态不能假设 256，未来做 RVV 时要按核处理。

早期我们尝试过 Linux 式的 `sched_setaffinity` + 运行时迁移（掩码、
dequeue/enqueue 运行中任务、`CPU_AFFINITY_ANY`），在并发压力下踩了两类
bug：

- 执行类选核把 **idle 任务**从它自己的核上搬走 → 调度器状态错乱、PC 跑进
  `g_task_stacks`；
- 任务还 `on_cpu` 在旧核时改目标核 → 锁所有权/`wake_pending` 竞争 →
  双重入队、栈被踩（`ra` 里出现 satp/sstatus 值）。

**结论：不做运行时迁移。** 改成 vendor HMP 风格的“分类 + 围栏”。

---

## 2. 模型：mark-then-spawn（标记后 spawn）

- 每个任务有 `exec_class`：
  - `0` = 默认类：**创建时固定落到 X100（0–7）**，A100 只留给 AI 类；
  - `1` = A100 类（K3 上固定 8–15）。
- 用户态写一次 `/proc/set_ai_thread`，把**当前任务**标成 A100 类。
- 标记**不会迁移当前任务**；之后由它 **fork/clone 出来的子任务**继承
  `exec_class`，在创建时选择一个 A100 CPU 作为初始 `cpu_affinity`，
  然后正常入队。
- 运行中的任务**永不迁移**；默认类任务（VMM/RT/控制面）在创建时就落
  X100，因此不会被调度到 A100。
- 结果：父进程（主线程）留在 X100，只有新 spawn 的 worker 落到 A100。

这正好对应 AI 运行时的典型用法：主线程/控制线程负责调度和 I/O，
标记后 spawn 一组 worker 去 A100 跑推理。

---

## 3. 实现

| 位置 | 作用 |
| --- | --- |
| `include/task/task.h` `task_t.exec_class` | 每任务执行类；`is_idle` 标记 idle |
| `fs/pseudofs/pseudofs.c` `/proc/set_ai_thread` | 写（任意内容）→ 当前任务 `exec_class=1` |
| `kernel/task/sched.c` `sched_pick_class_cpu()` | K3：class 0 → 0..7、class 1 → 8..15，各自 round-robin；其它平台返回 `CPU_AFFINITY_ANY` |
| `kernel/task/task.c` | `task_create_internal()` / `process_create()` 在创建时把 `CPU_AFFINITY_ANY` 收敛到默认类（X100） |
| `kernel/linux/core/proc_lifecycle.c` | fork/clone 继承 `exec_class`；class=1 时先设 `child->cpu_affinity` 再 `sched_enqueue` |
| `include/task/cpu.h` `cpu_t.has_h / vlenb` | 每核 H 能力与 VLEN |
| `kernel/task/riscv64/cpu_startup.c` | 次级核 bootstrap 同步 `g_cpu_has_h[]`、记录 vlenb |
| `boot/riscv64/exception.S` | 陷阱返回：无 H 跳过 `hstatus` |
| `kernel/task/riscv64/switch.S` | `arch_switch_to_user` + `arch_fork_resume_user` 两处同样保护 |
| `boot/riscv64/exception.c` | panic 路径的 `READ_HSTATUS()` 同样按 `g_cpu_has_h` 保护 |
| `/proc/cpuinfo` | 每核输出 `class / has_h / vlenb` |

### 3.1 为什么 `hstatus` 有三处

A100 跑用户态会经过三条返回路径，**任何一条漏保护都会非法指令**：

1. 普通陷阱返回（`exception.S`）；
2. 任务第一次进用户态（`switch.S: arch_switch_to_user`）；
3. **fork 出来的子进程第一次进用户态**（`switch.S: arch_fork_resume_user`）
   —— 这一处最隐蔽，表现是“`ls` 之类 fork/exec 才崩”。

三处都改成运行时判断：

```asm
    lw    t1, 0(tp)          /* cpu_id */
    la    t2, g_cpu_has_h
    add   t2, t2, t1
    lbu   t2, 0(t2)
    beqz  t2, .Lskip
    csrr  t1, hstatus
    ...
.Lskip:
```

---

## 4. 怎么用

### 4.1 命令行

```sh
# 把当前 shell（进程）标记为 A100 类
echo 1 > /proc/set_ai_thread

# 之后它启动的程序 / fork 出来的 worker 会落到 A100（8–15）
```

注意：**标记只影响之后创建的任务**；当前进程本身不会被搬走。如果想验证，
用 `ai-test`：

```sh
ai-test 16          # 父进程标记 → fork 1 个 worker；worker 应在 8–15
ai-test 16 stress   # 4 个 worker 并发
cat /proc/cpuinfo   # 看 class / has_h / vlenb
```

### 4.2 C 里（AI 运行时用法）

```c
/* 主线程：标记为 AI 类 */
int fd = open("/proc/set_ai_thread", O_WRONLY);
write(fd, "1", 1);
close(fd);

/* 之后创建的 worker 会自动落到 A100 */
pthread_create(&th, NULL, infer_worker, ...);
/* 或 fork() */
```

### 4.3 约束

- **不要**给 VMM、KVM、依赖 H 扩展的线程标记 AI 类（它们必须在 X100）；
- 向量上下文：**已在任务切换点保存/恢复 v0–v31**（`kernel/task/riscv64/vec*.{c,S}`），
  所以 A100 上可以正常跑 ncnn 这类多线程 RVV 负载；但**信号处理帧仍不保存
  向量状态**，信号 handler 里不要用 RVV。详见 [K3_YOLO.md](K3_YOLO.md) 第 5 节；
- 没有跨类负载均衡：AI 类任务固定摊在 8–15，默认类不限制；
- 标记是单向的（没有“取消 AI 类”的接口）。

---

## 5. 测试

```sh
ai-test 16
ai-test 16 stress
ls
ps
for i in 1 2 3 4 5; do ls / > /dev/null; done
```

预期：

- `worker` 的 `getcpu` 始终在 8–15；
- 父进程仍留在 0–7（标记不迁移）；
- fork/exec（`ls`、`ps`）不再触发 `hstatus` 非法指令。

---

## 6. 限制与下一步

1. **运行时迁移 / 跨类负载均衡**：当前只有 mark-then-spawn；如果将来要
   支持“运行中改类”，必须先解决 `on_cpu` 与 `wake_pending` 的锁竞争，
   不能简单改 `cpu_affinity`；
2. **向量状态**：v0–v31 已在调度切换点保存/恢复；剩余缺口是信号帧
   （`sigframe`/`ucontext`）和跨 VLEN 迁移，见 [K3_YOLO.md](K3_YOLO.md)；
3. **A100 的 OPP/频率、TCM/DMA、IME、ORT EP**：都还没接入内核；
4. **VMM 强制约束**：未来应在调度器里强制“VCPU 任务只能 X100”，
   而不是依赖用户态自觉；
5. **每类 runqueue / QoS / 能耗**：见
   [异构 AI 执行环境设计草案](HETEROGENEOUS_AI_DESIGN.md) 的长期目标。
