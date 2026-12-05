# cyclictest：绝对 deadline 唤醒延迟

> 2026-11-12。属于 `RT_TEST=1`，由 `make -C tests rt-test` 执行。

## 1. 它测什么

rt-tests 的 `cyclictest` 测的是同一个量：

> 一个按**绝对 deadline** 周期睡眠的实时线程，实际醒来时间比 deadline
> 晚了多少？

本项目的版本是**内核态**等价物（用户态 RT API 尚未实现，见
`docs/realtime/ARCHITECTURE.md` 的非目标）：

- 一个 **SCHED_FIFO 80** 的内核 RT 线程，钉在 **CPU0**；
- 周期用 `hrtimer_sleep_until(next)`，`next` 是绝对时间；
- x86_64 有 TSC-deadline oneshot 时周期 **1ms**；aarch64/riscv64 目前
  回退到 **100Hz tick**，周期 10ms；
- 先跑 100 轮 warmup 丢弃，再记录 **2000 轮**；
- 同时跑一个 **NORMAL hog** 钉 CPU0，填满 RT 线程睡眠的窗口，
  让“RT 醒来时抢占一个正在跑普通任务的 CPU”成为常态；
- 醒来后 `latency = now - deadline`；如果已经错过下一个 deadline，
  记一次 `overrun` 并把 `next` 重同步到 `now + period`，不补跑；
- 统计 `min/avg/p50/p99/p99.9/max`、`stddev`（标准差）、`jitter`
  （max−min）、`overruns`、`overrun_ppm`、`early`（早醒次数）；
- 直方图固定按 `<1/<2/<5/<10/<20/<50/<100µs/overflow` 分桶，合计必须
  等于 samples；
- `drift` 是已测样本首尾实际跨度与理想 `(samples-1)*period` 的差，
  反映 timer/时钟的累计漂移（有 overrun 重同步时会包含重同步量）；
- x86 oneshot 下额外记录 **IRQ timer latency**：`deadline → timer ISR
  入口`。总延迟是 `deadline → RT 线程运行`，两者之差就是 ISR 唤醒后
  到线程真正被调度的那一段（对应 rtla timerlat 的 IRQ/Thread 拆分）。

输出（`tests/suites/rt_test.py` 解析）：

```text
=== CYCLICTEST: PASS period=1000000 warmup=100 cycles=2000 samples=2000 \
    min=3046 avg=3362 p50=3151 p99=6222 p999=22170 max=80027 \
    stddev=1908 jitter=76981 drift=-34 overrun_ppm=0 \
    irq_n=2000 irq_min=714 irq_avg=908 irq_p99=3421 irq_max=77682 \
    overruns=0 early=0 hog=1 hog_iters=... \
    hist=0/0/1933/61/4/1/1/0 ===
```

单位都是纳秒。`hog_iters` 是 NORMAL 忙循环实际完成的迭代数；`hog=1`
只说明线程创建成功，`hog_iters>0` 才证明它真的获得了 CPU 时间。
非 oneshot 架构没有编程 deadline，输出 `irq_n=0`。

## 2. 怎么跑

推荐走测试框架（自动构建 `rt-test` 变体、自动解析和判阈值）：

```bash
make -C tests rt-test ARCHES=x86_64
# 三架构：
make -C tests rt-test
```

手工启动（串口日志里看 `=== CYCLICTEST ...`）：

```bash
make PLATFORM=qemu-virt-x86_64 RT_TEST=1 LOG=info run
# 有 rootfs 也可以：
make PLATFORM=qemu-virt-x86_64 RT_TEST=1 LOG=info run-fs
```

它和 `RT_SCHED/RT_WORKER/RT_MUTEX/RT_EVENT` 自测一起运行；`RT SCHED TEST:
PASS` 会在 cyclictest 完成后打印。

## 3. 实测样例（x86_64 KVM，SMP=1）

2026-11-12，QEMU `q35 -enable-kvm -cpu host`，`LOG=info`，多次运行：

```text
period=1000000ns warmup=100 cycles=2000 samples=2000
run A: min/avg/p50/p99/p999/max = 2323/2971/2425/11752/24214/152537 ns
run B: min/avg/p50/p99/p999/max = 2322/3291/2707/8587/46264/82876 ns
run C: min/avg/p50/p99/p999/max = 2290/2810/2593/6433/17944/19796 ns
overruns=0 early=0 hog=1

timerlat 拆分（同一次 run）：
irq_n=2000 irq_min/avg/p99/max = 563/852/4116/103097 ns
```

IRQ 部分通常在亚微秒到几微秒；总延迟的剩余部分主要是 ISR 唤醒后
等待 RT 线程被调度。两者使用同一个 deadline，可以在一次回归里
判断“是中断来晚了”还是“中断来了但线程没及时跑”。

- p50 ~2.4–2.7µs，p99 ~4.4–11.8µs，max ~18–153µs；
- 这是 QEMU/KVM 的单次结果，不是裸机保证；max 对宿主调度抖动敏感，
  两次 max 差一倍属于正常波动；
- aarch64/riscv64 是 TCG，绝对延迟被放大，只适合同架构前后对比；
- 没有 oneshot 的架构周期是 10ms（tick 回退），不要把它的绝对值和
  x86 的 1ms 结果直接比较。

同一次 `make -C tests rt-test` 的 TCG 结果（仅说明测试路径通，不是性能）：

```text
aarch64: period=10000000ns avg=5023241 p99=10038208 p999=12953152
         max=13800064ns overruns=28
riscv64: period=10000000ns avg=3601467 p99=3916800  p999=5196600
         max=10350700ns overruns=1
```

TCG 下 aarch64/riscv 的 avg/p99 落在 10ms tick 量级、overrun 不为 0，
是“没有 oneshot hrtimer”的预期结果；接上 oneshot 后应回到 µs 级。
门禁对非 KVM 架构只校验样本数/负载标记，不卡绝对阈值。

### 3.1 可视化（一次具体运行）

以下数据来自一次 x86_64 KVM 运行：

```text
period=1000000 warmup=100 cycles=2000 samples=2000
min=2338 avg=2503 p50=2397 p99=4575 p999=10814 max=12689
overruns=0 early=0 hog=1
```

![cyclictest 1ms latency](cyclictest_1ms.png)

深色版：[cyclictest_1ms_dark.png](cyclictest_1ms_dark.png)。

| 指标 | 延迟 | 占 1ms 周期 |
| --- | ---: | ---: |
| min | 2.34 µs | 0.23% |
| avg | 2.50 µs | 0.25% |
| p50 | 2.40 µs | 0.24% |
| p99 | 4.58 µs | 0.46% |
| p99.9 | 10.81 µs | 1.08% |
| max | 12.69 µs | 1.27% |
| overrun | 0 / 2000 | — |
| early | 0 | — |

**怎么读：**

- 99% 的唤醒在 deadline 后 **4.58 µs** 内完成；99.9% 在 **10.81 µs** 内；
  最坏一次 **12.69 µs**；
- 12.69 µs 只占 1ms 周期的 **1.27%**；距离漏掉一个周期还有约 **987 µs**
  余量；
- `overruns=0` 表示 2000 个周期里没有一次醒来晚于下一个 deadline；
  `early=0` 表示没有提前醒；
- 分布很紧：p50 2.40 µs，max 12.69 µs，max 约为 p50 的 5.3 倍。这个尾部
  更像宿主 KVM 调度抖动/单次 cache 干扰，而不是调度器路径的系统性成本；
- 本次同时跑了 NORMAL hog，所以这段延迟包含了“RT 线程抢占一个正在忙
  循环的普通任务”的成本。

**边界：** 这是 QEMU/KVM、内核 RT 线程、2000 个样本的结果，不是裸机
保证，也不是硬实时认证；用户态 syscall/页错误/IRQ 风暴下的延迟要另外测。

加入 `hog_iters` 后的一次同场景 x86_64 KVM 运行：

```text
min/avg/p50/p99/p999/max = 2344/2690/2419/7325/17830/19315 ns
overruns=0 early=0 hog=1 hog_iters=6467515359
```

约 2.1 秒内 hog 完成了 **64.7 亿次**忙循环迭代，证明它确实在 RT 线程
睡眠的窗口里持续运行；三架构的 `make -C tests rt-test` 都会断言
`hog_iters > 0`。

生成这张图：

```bash
python3 tools/plot_cyclictest.py \
  --period-ns 1000000 --warmup 100 --samples 2000 \
  --min-ns 2338 --avg-ns 2503 --p50-ns 2397 \
  --p99-ns 4575 --p999-ns 10814 --max-ns 12689 \
  --overruns 0 --early 0 \
  --out docs/realtime/cyclictest_1ms.png

# 深色版加 --dark，换 --out：
python3 tools/plot_cyclictest.py ... --dark \
  --out docs/realtime/cyclictest_1ms_dark.png
```

## 4. 判据

`tests/suites/rt_test.py` 里：

- `warmup == 100`、`cycles == 2000`、`samples == 2000`；
- 直方图合计等于 samples；`stddev <= jitter`；`overrun_ppm` 与
  `overruns/samples` 一致；
- 1ms oneshot 周期下：`irq_n == samples`，`irq_min <= irq_avg <= irq_max`，
  `irq_max <= max`（ISR 入口不可能晚于线程运行），`irq_max < 5ms`；
  非 oneshot 架构要求 `irq_n == 0`；
- x86_64 + KVM：`period == 1ms`、`p99 < 1ms`、`max < 5ms`、
  `irq_p99 < 1ms`。
  这是**回归门禁**（防止 hrtimer/调度路径退化），不是“软实时验收线”。
  真正的验收线应来自目标硬件上的控制环预算（见
  `docs/reports/ROBOTICS_RT_BASE.md`）；
- 其它架构只校验样本数/负载标记，打印延迟；TCG 不适合卡绝对阈值。

## 5. 与 rt-tests cyclictest 的差异

| 项 | rt-tests | 本测试 |
| --- | --- | --- |
| 线程 | 用户态 pthread | 内核 RT 线程 |
| 优先级 | `sched_setscheduler` | 内核 `task_create_kernel_rt` |
| 睡眠 | `clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME)` | `hrtimer_sleep_until()` |
| 内存 | `mlockall` 后无页错误 | 无用户 mm，无页错误 |
| 负载 | 可配多种 load | 一个 NORMAL CPU hog |
| 拆分 | `rtla timerlat` 可分开看 IRQ/Thread | x86 oneshot 下输出 IRQ timer latency；总延迟即 Thread 部分 |
| 用途 | 用户态端到端延迟 | 内核调度/hrtimer 回归 |

等 `sched_setscheduler` / `mlockall` / `clock_nanosleep` 落地后，应再加
一个用户态 `/bin/cyclictest`；这个内核版本保留为“去掉了 syscall/页错误
噪声”的下界基线。

## 6. 后续增强

1. aarch64/riscv64 接 oneshot hrtimer 后，周期降到 1ms 甚至 100µs；
2. 增加网络/磁盘/NPU 并行 load，观察 IRQ/缓存干扰；
3. 用 GPIO 翻转 + 示波器测“中断→RT 任务→执行器”的端到端延迟；
4. 在实机（RK3588）上跑 1h/72h，记录 p99/max 漂移；
5. 用户态 cyclictest 与 `mlockall`/PI futex 一起加入，形成完整的
   “用户 RT 应用”门禁。

## 7. 代码位置

- `tests/unit-test/cyclictest.c` —— 测试本体；
- `tests/unit-test/rt_sched_test.c` —— 在 `RT_TEST=1` 的末尾调用；
- `tests/suites/rt_test.py` —— 解析、打印、按架构判阈值；
- `include/time/hrtimer.h` / `kernel/time/hrtimer.c` —— oneshot/回退睡眠；
- `docs/realtime/RT_DEMO_RESULTS.md`、`R0_BASELINE.md` —— 相关调度/IRQ
  延迟基线。


## 4. aarch64 真机：RK3588 + CNTP oneshot

2026-12-05。`VNPU=0`，SMP=8，`RT_TEST=1` 首次在真机上跑 1ms 周期：

```text
=== CYCLICTEST: PASS period=1000000 warmup=100 cycles=2000 samples=2000     min=2916 avg=3100 p50=3041 p99=3750 p999=3750 max=3750     stddev=203 jitter=834 drift=208 overrun_ppm=0     irq_n=2000 irq_min=291 irq_avg=416 irq_p99=541 irq_max=541     overruns=0 early=0 hog=1 hog_iters=425752523     hist=0/0/2000/0/0/0/0/0 ===
```

- 周期从 tick 回退的 10ms 降到 **1ms**；hrtimer 用 CNTP_CVAL/PPI 26；
- 全部 2000 个样本落在 **2–5µs** 桶；p99/max 约 **3.75µs**；
- timer ISR 入口 0.29–0.54µs，剩余是唤醒 RT 线程的调度时间；
- `overruns=0`；
- 同一次运行 OSLAT：`avg=85ns max=3500ns over_10us=0`。

### 4.1 `RT WORKER`/`RT EVENT` 在真机上失败：boot 上下文关中断

同一次 `RT_TEST=1` 里，worker/obs/event 三项最初是失败的：

```text
RT WORKER TEST: rate 20 ticks in 200000209 ns (period 1000000)
RT EVENT TEST: FAIL (event-sync) timeout=0 posted=0 processed=0 dropped=0
```

根因不是 hrtimer 或共享页，而是 **boot/idle 上下文的 IRQ 状态**：

- aarch64 进入 `kernel_main` 时 PSTATE.I 仍为 1，而 `RT_TEST=1` 的调用点
  就在 boot 上下文（`task_current()->name == "idle/0"`）；
- `run_rt_sched_test()` 全程在关中断状态下跑，1ms worker 的 hrtimer
  deadline 只能在别的上下文（klogd、worker 自己）trap 返回时被“顺带”
  兑现，周期退化成 10ms tick，正好是 20 ticks/200ms；
- `RT EVENT TEST` 的 event worker 超时/事件同步同样依赖定时器中断，
  因此 timeout=0、posted=0；
- 场景 1–4 不依赖中断，所以它们一直 PASS，掩盖了这个问题
  （`RT SCHED TEST: PASS` 当时也不汇总子项失败）；
- cyclictest/OSLAT 不受影响：它们跑在独立的 RT 内核任务里，中断是开的。

修复：自测入口显式开中断（`run_rt_sched_test()` 和 `run_rt_demo()`）：

```c
arch_irq_enable();
```

2026-12-05 复跑（同一块 RK3588，`VNPU=0`，SMP=8）：

```text
=== RT WORKER TEST: PASS period=1000000 periodic=1 ticks=208 misses=0 exec_max=1458 ===
=== RT OBS TEST: PASS reset=1 wd_tested=1 wd_checks=3 wd_trips=2 ===
=== RT EVENT TEST: PASS timeout=1 posted=84 processed=84 dropped=36 ===
=== CYCLICTEST: PASS ... min=2875 avg=3109 p99=3667 max=3708 overruns=0 ===
=== RT DEMO pingpong: n=5000 min=2625 avg=2732 max=6417 ns ===
=== RT DEMO preempt: n=50 min=2333 avg=2450 max=2917 ns ===
```

本次复跑所有子项均为 PASS。注意：`RT SCHED TEST` 的最终 PASS 行目前
不聚合子项失败（worker 返回 void、event 在另一个文件里），判据仍靠
`tests/suites/rt_test.py` 的 `=== RT ... TEST: FAIL` 禁止模式。
