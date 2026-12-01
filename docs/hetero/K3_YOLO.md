# K3 上跑 YOLO 识别（musl + ncnn + RVV）

- 状态：**QEMU 已验证；K3 上板待复测**（2026-12-01，`k3-ai` 分支）
- 平台：SpacemiT K3 CoM260 IFX（8×X100 + 8×A100）
- 相关：[执行类设计](K3_EXEC_CLASS.md)、[异构 AI 设计](HETEROGENEOUS_AI_DESIGN.md)、
  [K3 移植笔记](../../platforms/k3-riscv64/K3_PORTING.md)

---

## 1. 结论先说

不走厂商的 glibc ONNX Runtime / SpaceMIT EP，而是：

```text
YOLOv8n (640×640, COCO 80 类)
   │  离线：ncnn + ncnnoptimize（fp16 → fp32）
   ▼
y8n.param / y8n.bin  ──►  /models/
   │
   ▼
yolo-detect（musl 静态链接, ncnn RVV 内核）
   │  pthread worker 继承 A100 执行类
   ▼
8×A100 RVV 推理 + 自带 letterbox / DFL / NMS
   │
   ▼
串口打印 person/bus/...；可选输出带框 PPM
```

已经验证的部分：

- **QEMU user-mode**（`qemu-riscv64-static -cpu rv64,v=true,vlen=1024`）：
  同一份 RISC-V 二进制、同一份模型，输出与 x86 host 完全一致：
  `person 0.880 / 0.876 / 0.872`、`bus 0.846`（`apps/rknn-aarch64/yolo/bus.png`）。
- **QEMU system**（Avatar 内核 + 4 vCPU + RVV，8 threads / 4 harts 强制抢占）：
  输出与 host 完全一致：`person 0.880/0.876/0.872`、`bus 0.846`、
  `person 0.326`，`objects=5`。这一步同时验证了 RVV 上下文的保存/恢复
  （否则 8 个 worker 抢 4 颗核会踩向量寄存器）。TCG 下单次前向 ~39–43 s，
  只说明功能正确，不是性能数据。
- **K3 实机（kernel_rvvec）**：16 核、A100 `vlenb=128`，8 线程跑通，
  检测结果与 host **完全一致**；单次前向约 **1.97 s（0.51 FPS）**。
  这个数字是 ncnn 的 OpenMP 循环没有并行化导致的；并行尝试已回退到
  单线程基线，见 §7。

当前基线是 **0.51 FPS**（单线程 ncnn，YOLOv8n fp32）；要往上走看
§7 的 int8 / IME / TCM 方向。

---

## 2. 为什么是 ncnn，而不是厂商 EP

| | 厂商 ORT + SpaceMIT EP | 本方案 |
|---|---|---|
| 用户态 | glibc（`libonnxruntime.so` + `libspacemit_ep.so`） | **musl 静态**，不依赖 glibc |
| 依赖 | 厂商闭源 .so、`/dev/tcm`、`/dev/ai_dma`、spert/spine 运行时 | 只有 ncnn + 模型文件 |
| 性能 | 用 IME/TCM，YOLOv8s 约 31 FPS（Linux 基线） | 只用 RVV，YOLOv8n 预计 5–15 FPS 量级 |
| 可控性 | 受厂商 ABI/许可证限制 | 源码可改，能逐步加 IME/TCM |

这是刻意的取舍：先把“Avatar 上能跑识别”打通，再谈用 IME/TCM 追性能。
`HETEROGENEOUS_AI_DESIGN.md` 里的 M2 目标是“优先厂商 EP”；本文件是它的
musl 备选路径，二者不冲突。

---

## 3. 模型与输出

`y8n` 是 ncnn 格式的 YOLOv8n：

- 输入：`in0`，`c=3, w=640, h=640`，RGB，`/255`（letterbox 到 640，pad=114）。
- 输出：`out0`，ncnn 2D Mat，**`w=144, h=8400`**（注意是 anchor-major，
  不是 ONNX 的 `[1,84,8400]`）。每一行是一个 anchor 的 144 个值：
  - `[0..63]`：DFL 距离 logits，side-major（side k 占 `k*16..k*16+15`）；
  - `[64..143]`：80 类 logits，需要 sigmoid。
- anchor 顺序：80×80（stride 8）→ 40×40（16）→ 20×20（32），各自按
  `y` 行优先。
- 解码（`apps/c/yolo_detect.cpp` 的 `decode()`）：
  1. 每类取 max logit，`sigmoid` 得到分数；
  2. 对每个 side 的 16 个 bin 做 softmax，`sum(bin * prob)` 得到距离；
  3. `cx=(gx+0.5)*stride, cy=(gy+0.5)*stride`，`x0=cx-l*stride` 等；
  4. letterbox 反变换，类别内 NMS。

模型来源：ncnn-android-yolov8 的 `yolov8n.ncnn.param/bin`（fp16），
用 x86 的 `ncnnoptimize ... 0` 转成 fp32：

```sh
# 只需要做一次；产物在 build/models/
curl -L -o build/models/yolov8n.ncnn.param \
  https://github.com/nihui/ncnn-android-yolov8/raw/master/app/src/main/assets/yolov8n.ncnn.param
curl -L -o build/models/yolov8n.ncnn.bin \
  https://github.com/nihui/ncnn-android-yolov8/raw/master/app/src/main/assets/yolov8n.ncnn.bin
# 校验大小必须是 6315484 字节，否则是半截文件
test "$(stat -c%s build/models/yolov8n.ncnn.bin)" = 6315484

# ncnn 官方 ubuntu release 里带 x86 的 ncnnoptimize
unzip ncnn-20250503-ubuntu-2204.zip
LD_LIBRARY_PATH=ncnn-20250503-ubuntu-2204/lib:ncnn-.../lib \
  ncnn-20250503-ubuntu-2204/bin/ncnnoptimize \
  build/models/yolov8n.ncnn.param build/models/yolov8n.ncnn.bin \
  build/models/y8n.param build/models/y8n.bin 0
```

> ⚠️ 下载不完整时 `ncnnoptimize` 可能仍“成功”，但检测头权重是错的，
> 表现为所有类别 logits 为 0（sigmoid 后全是 0.5 的 teddy bear）。
> 一定先核对字节数。

---

## 4. 构建

```sh
# 首次准备（见脚本头部注释）
tools/build_yolo_ncnn.sh k3-riscv64
# 产物：build/k3-riscv64/yolo-detect（约 1.2 MiB，静态链接）

# 生成带 AI 内容的 rootfs（跳过 LTP / guest，省 ~130 MiB）
make PLATFORM=k3-riscv64 LOG=info SMP=16 AI_ROOTFS=1 rootfs
```

`AI_ROOTFS=1` 会额外安装：

```text
/bin/yolo-detect
/models/y8n.param
/models/y8n.bin
/models/bus.ppm
```

普通 `rootfs` 不受影响（LTP/guest 仍然安装）。

构建链要点：

- 仓库默认的 `riscv64-linux-musl-gcc` 是 **GCC 11.2 + binutils 2.37**，
  不认识 RVV 1.0 的 `vsetvli/vle8.v`。用户态用 **Zig 0.13 的 clang 18**
  （`-mcpu=generic_rv64+v+a+c+d+f+m`）编译；内核仍用原工具链。
- ncnn 配置：`NCNN_VULKAN=OFF`、`NCNN_OPENMP=OFF`、`NCNN_RUNTIME_CPU=OFF`、
  `NCNN_RVV=ON`、`NCNN_ZFH=OFF`、`NCNN_ZVFH=OFF`。关 ZFH/ZVFH 是因为
  clang 18 能编标量 half，但 ncnn 的 RVV fp16 路径在这个组合下编译不过；
  YOLOv8n 用 fp32 权重即可。
- ncnn 静态库约 44 MiB，但只链接实际用到的层；最终二进制 1.2 MiB。

---

## 5. 内核侧改动（`k3-ai` 分支）

### 5.1 用户态 RVV 上下文

pnnx/ncnn 的 worker 数常常大于 A100 核数，同一颗核上会发生两次用户态向量
计算之间的任务切换。原来 `trap_frame_t` 只保存 `f0–f31`，**没有 v0–v31**，
两个线程会互相踩向量寄存器。新增：

| 位置 | 作用 |
|---|---|
| `kernel/task/riscv64/vec_regs.S` | 32 个向量寄存器的 save/load（4 KiB） |
| `kernel/task/riscv64/vec.c` | `riscv_vec_probe()` / `riscv_vec_switch()` / `riscv_vec_reset()` |
| `include/task/task.h` `task_t.vec_state` | 每任务一块 `TASK_VEC_STATE_BYTES`（4160 B）静态池 |
| `kernel/task/sched.c` | `arch_task_switch()` 之前调用 `riscv_vec_switch()` |
| `kernel/task/riscv64/cpu_startup.c`、`cpu.c` | 运行时探测 V，置 `sstatus.VS=Initial` 并记录 `vlenb` |
| `kernel/linux/exec/exec.c` | exec 成功后 `riscv_vec_reset()`，清掉旧程序的向量状态；auxv 增加 `AT_HWCAP`（V/F 位） |
| `fs/pseudofs/pseudofs.c` | `/proc/self/auxv`（ncnn 在 Linux 上只读这个文件判断 V，不调用 `getauxval`） |

设计取舍：

- **只在任务切换点保存/恢复**，不在每个 trap 上做。内核自己不执行向量指令，
  定时器中断不会碰 v0–v31；4 KiB/trap 的代价没有必要。
- 切出时只有 `sstatus.VS == Dirty` 才落盘；新任务第一次调度时把向量寄存器
  清零，避免读到上一个任务的残留。
- **不支持跨 VLEN 迁移**：保存时的 `vlenb` 与当前核不一致就丢弃并清零。
  执行类模型本来就不允许 X100/A100 之间迁移。
- `vtype`/`vl` 是 **只读 CSR**（RVV 1.0），不能 `csrw`；但**必须恢复**：
  抢占可能发生在两条依赖同一 `vl/vtype` 的向量指令之间。用寄存器形式的
  `vsetvl t5, t2, t1`（保存的 vl/vtype）恢复，vstart/vcsr 再分别 `csrw`。
  这一点踩过两次：直接 `csrw 0xc21` 会非法指令 panic；只恢复 v0–v31 而
  不恢复 vtype/vl，会在 8 线程 / 4 核的抢占下把 ncnn 的卷积核跑飞
  （SIGSEGV @ `conv3x3s1_pack1ton_rvv`）。
- **K3 实机的 `vsetvli` 行为**：`vsetvli x0, x0, e8, m1, ta, ma`
  （AVL=x0、rd=x0）在 K3 上执行后，随后的 `vle8.v` 仍然非法指令
  （`stval=0x02050007`，pc 已 4 字节对齐）。改成
  **`vsetvli t5, t0, e8, m1, ta, ma`（AVL=vlenb、rd=t5）= `0x0c02ff57`**
  后，实机正常启动并跑完 8 线程检测。收尾恢复用 `vsetvl t5, t2, t1`
  （`0x8063ff57`）。这两个编码写死在 `vec_regs.S` 里，注释了来源。
- **取指对齐**：手写 `.word` 必须配 `.option norvc` + `.option norelax`
  （并 `.align 3`），否则 RVC 压缩/链接松弛会把 32 位向量指令推到
  2 mod 4 地址；QEMU 不检查，K3 硬件会报非法指令。
- 已知限制：**信号处理帧不保存向量状态**。信号 handler 如果用 RVV，返回后
  被中断代码的 v0–v31 会丢。ncnn/常规程序不依赖这个；后续要补
  `__riscv_ctx_hdr` 的 V 扩展。

### 5.1.1 上板兜底：`RV_VEC_CTX=0`

K3 实机上 S-mode 执行 `vle8.v` 会报非法指令（U-mode 的厂商库正常），
在查清之前可以用：

```sh
make PLATFORM=k3-riscv64 LOG=info SMP=16 RV_VEC_CTX=0 kernel
```

关掉内核里的向量保存/恢复（`riscv_vec_switch()` / `riscv_vec_reset()`
直接返回），但 `riscv_vec_probe()` 仍然打开 `sstatus.VS`，**用户态 ncnn 的
RVV 不受影响**。

适用条件：AI worker 数 == A100 核数（8 threads / 8 核，1:1）且只有一个
AI 进程；此时没有“两个向量任务抢同一颗核”的场景，不保存上下文也能跑。
多 AI 任务/线程数大于核数时**必须**用 `RV_VEC_CTX=1`，否则会踩向量寄存器。

### 5.2 调度器返回真实 CPU 掩码

以前 `sched_getaffinity` 一律返回 `{0}`，等于告诉 runtime 只有一颗核；
`std::thread::hardware_concurrency()` 会退化成 1。现在：

- K3（16 核）：class 0 → `0..7`，class 1 → `8..15`；
- 其它平台/核数不足 16：全部在线核；
- `sched_setaffinity` 仍然**不做运行时迁移**（见 K3_EXEC_CLASS.md），
  只校验用户指针并返回 0。

---

## 6. 运行

### 6.1 QEMU（本机验证）

```sh
# 需要 QEMU 8.2+；mk/toolchain.mk 已经给 riscv64 加了 v=true/vlen=1024
make PLATFORM=qemu-virt-riscv64 AI_ROOTFS=1 rootfs
make PLATFORM=qemu-virt-riscv64 run-fs
# 在 QEMU shell 里：
/bin/yolo-detect /models/y8n.param /models/y8n.bin /models/bus.ppm 8 1
```

QEMU TCG 下 8 线程一次前向约 20 s 量级（纯模拟，别拿它当性能基线）。

### 6.2 K3 上板

和原来的上板流程一样（见 `K3_QUICKSTART.md`）：

```text
load mmc 0:1 0x140000000 /k3/kernel_riscv64.bin
load mmc 0:1 0x160000000 /k3/rootfs-riscv64.img
go 0x140000000
```

进 shell 后：

```sh
cat /proc/cpuinfo | head -40        # 确认 16 核、vlenb=32/128
echo 1 > /proc/set_ai_thread        # 可选；yolo-detect 自己会标
/bin/yolo-detect /models/y8n.param /models/y8n.bin /models/bus.ppm 8 10
```

预期串口输出：

```text
yolo: main cpu=12, marking AI...
yolo: marked AI class (children -> A100 8..15)
yolo: image 640x640, threads=8 iters=10
yolo: worker start cpu=8
yolo: warmup 0 ...
yolo: iter 0 ... fps=... objects=5
yolo: person 0.880 [...]
yolo: bus    0.846 [...]
```

`yolo-detect` 的执行模型：

1. 主线程在 X100 上 `open("/proc/set_ai_thread")` 标记当前进程；
2. `pthread_create` 出一个 worker → 创建时落到 A100；
3. worker 加载 ncnn 模型并 `set_num_threads(N)`；ncnn 线程池由 worker 创建，
   继承 `exec_class=1`，全部落到 A100；
4. 主线程留在 X100 做 I/O。

### 6.3 参数

```text
yolo-detect <param> <bin> <image.ppm> [threads] [iters] [out.ppm]
```

- `threads` 默认 8；A100 有 8 颗，先试 4 和 8 两档。
- `iters` 只统计 `iter` 行，前面有 2 次 warmup。
- `out.ppm` 可选；给路径时把框画到 PPM 上，方便拷回 host 转 PNG。
- 输入目前只支持 **P6 PPM**（避免引入图像库）。`bus.ppm` 由
  `apps/rknn-aarch64/yolo/bus.png` 转换得到。

---

## 7. 预期性能与后续

参考数据（同一模型、同一份二进制）：

| 环境 | 线程 | 单次前向 |
|---|---:|---:|
| x86 host（ncnn AVX2） | 4 | ~90 ms |
| qemu-riscv64 user（TCG, RVV 1024） | 2 | ~21 s |
| **K3 A100（首测，未并行）** | 8 | **1.97 s / 0.51 FPS** |

当前基线就是 **0.51 FPS（1.97 s/帧，单线程）**。

原因：ncnn 的 RVV 卷积循环用
`#pragma omp parallel for num_threads(opt.num_threads)`，而 Zig/clang 的
OpenMP 支持不可用、musl 也没有 libomp；`-fopenmp=libgomp` 不会生成
`GOMP_parallel`，实际是单线程在跑。

试过三种并行方案，均已回退：

1. 每层 `pthread_create` 7 个线程：Avatar `TASK_MAX=64` 被打满，
   出现 `[clone] no free task slots`，且创建失败会漏算 chunk；
2. 常驻 worker + `pthread_cond`：Avatar 的 cond broadcast 多等待者会丢唤醒，
   板级直接卡死；
3. 常驻 worker + per-worker futex：功能正确，但 ncnn 的并行循环很多只有
   3/4/16 个输出通道，8 路线程的同步/唤醒开销吃掉收益，QEMU 下无加速。

结论：**纯 RVV fp32 + ncnn 的线程模型在 K3 上不是性能突破口**；要提升
FPS，应该走 int8 量化和 SpacemiT IME/TCM，而不是继续加 pthread。

K3 的 A100 有 1024-bit RVV、8 核、2.0 GHz；YOLOv8n 是 8.7 GFLOPs，
RVV 理论上限远高于 15 FPS。ncnn 的 RVV 卷积效率、内存带宽和线程池调度
决定实际值。先拿到实测，再决定优化方向：

1. **int8 量化**：ncnn 的 int8 卷积 + `ncnn2table` 校准；RVV int8 内核
   通常比 fp32 快 2–3 倍。
2. **TCM**：把权重/激活放进 3 MiB TCM（需要先做 `/dev/tcm` 或直接用
   A100 的 TCM 物理窗口），ncnn 目前不支持 TCM，需要改后端。
3. **IME**：SpacemiT vmadot 矩阵指令，理论上是最大的性能来源；ncnn 没有
   IME 后端，需要在 `convolution_riscv` 里加 IME kernel（工作量大）。
4. **前后处理**：letterbox/NMS 目前在 CPU 上单线程，占比小，但可以挪到
   A100 worker 里并行。

---

## 8. 排障

| 现象 | 原因/处理 |
|---|---|
| `extract failed` / `load fail` | 模型 param/bin 不匹配；fp16 模型需要先 `ncnnoptimize ... 0` 转 fp32 |
| 全是 `teddy bear 0.5` / 分数 ≤0.5 | 模型 bin 下载不完整（字节数不对），或 fp16→fp32 转换时文件被截断 |
| K3 上 `Illegal instruction`（用户态） | 确认内核是 `k3-ai` 带 RVV 上下文的版本；`cat /proc/cpuinfo` 每核 `vlenb` 应为 32/128 |
| `mark_ai` 失败 | `/proc/set_ai_thread` 不存在/只读；该程序会退化为 X100 运行并打印 WARN |
| 线程没落在 8–15 | 先 `echo 1 > /proc/set_ai_thread` 再启动；`ai-test 16` 是同一套机制的回归 |
| QEMU 上 `-cpu rv64` 没有 V | 必须 `-cpu rv64,v=true,vlen=1024`；仓库的 `QEMU_FLAGS` 已包含 |
| exec/busybox 启动即 panic（`csrw 0xc21`） | 恢复了只读的 vtype/vl CSR；`vec_regs.S` 不应写 0xc20/0xc21 |

---

## 9. 文件清单

```text
apps/c/yolo_detect.cpp                    检测程序（ncnn + PPM）
tools/build_yolo_ncnn.sh                  Zig/musl/RVV 构建脚本
kernel/task/riscv64/vec_regs.S            RVV 寄存器 save/load
kernel/task/riscv64/vec.c                 probe / switch / reset
include/task/task.h                       task_t.vec_state 等
kernel/task/sched.c                       切换点调用
kernel/task/riscv64/cpu_startup.c         V 探测
kernel/task/cpu.c                         BSP V 探测
kernel/linux/exec/exec.c                  exec 后清向量状态
kernel/linux/syscall.c                    sched_getaffinity 真实掩码
mk/rootfs.mk / tools/make_rootfs.sh       AI_ROOTFS=1
```
