# K3 TCM/IME 落地计划（Avatar OS）

- 状态：草案，Phase 0 未开始
- 日期：2026-12-02
- 基线：K3 A100 + ncnn fp32 RVV，YOLOv8n 640×640，**0.51 FPS**（单线程）
- 关联：[K3_YOLO.md](K3_YOLO.md)、[HETEROGENEOUS_AI_DESIGN.md](HETEROGENEOUS_AI_DESIGN.md)、[IDEAS.md](IDEAS.md)

---

## 0. 结论摘要

1. **TCM 总量 3 MiB，不是每核 3 MiB**：8 块 × 384 KiB，按 `cpu_id` 一块；
   2 个 A100 cluster 各 1.5 MiB（4×384 KiB）。它适合放**权重/激活 tile**，
   放不下整个 YOLOv8n（fp32 13 MB，INT8 约 3.2 MB）。
2. **TCM 单独收益有限（10–30%）**，它的主要价值是作为 **IME 的片上 staging**。
3. **IME 是数量级收益**，但“IME 在 A100 还是 X100”存在公开资料冲突，
   **必须 Phase 0 用 `vmadot` SIGILL 探针在实机确认**，不能先写后端。
4. 计划分 6 个阶段，总计 **3–5 个月/1 人**；两个硬门槛：
   - Phase 0：IME 指令在目标 class 可用、TCM 可映射；
   - Phase 3：IME 微内核相对 RVV GEMM **≥5×**。
5. **单模型 FPS 追上厂商 EP 是现实目标，超过它很难**；
   Avatar 更可能赢在 **RT+AI 混合尾延迟、多模型隔离、启动/内存占用、
   零拷贝视觉流水线**，而不是峰值 FPS。

---

## 1. 现状

### 1.1 已经跑通的

- K3 16 核分区：X100 0–7（`rv64imafdcvh`，VLEN=256）、
  A100 8–15（`rv64imafdcv`，VLEN=1024，无 H）。
- A100 执行类 + RVV 用户态上下文保存/恢复 + `/proc/self/auxv`/HWCAP。
- ncnn YOLOv8n 检测：`apps/c/yolo_detect.cpp`，A100 上 0.51 FPS。
- AI rootfs / TFTP 启动 / 文档。

### 1.2 还没有的

- TCM 驱动、用户态 TCM 分配/映射 ABI；
- ncnn 的 TCM allocator / 权重流式加载；
- IME 后端、IME 微内核；
- 8 线程并行（此前 pthread 池因 task slot/cond/收益问题已回退）。

### 1.3 为什么现在做

ncnn 的 RVV 卷积在 K3 上受限于：

- 单线程（Zig/musl 无 OpenMP；pthread 池尝试已回退）；
- fp32 + DRAM 带宽；
- 没有用 A100 的矩阵指令。

厂商 EP 已经证明同一颗芯片上 **IME + INT8 + TCM** 能把 YOLOv8s 做到
31–39 FPS；这是必须补的课。

---

## 2. 事实核对

### 2.1 TCM

Linux 侧观察到的布局：

```text
tcm 0.tcm: direct mmap phys 0x0 size 0x300000
          block_size 0x60000 block_num 8 via /dev/tcm
```

- 总大小 `0x300000` = 3 MiB；
- 8 块 × `0x60000` = 384 KiB；
- `libspine_tcm` 的 API 按 `cpu_id` 取块：
  `spine_tcm_runtime_mem_get(cpu_id)` / `mem_release(cpu_id)`；
- 2 个 A100 cluster，每 cluster 4 核 + 1.5 MiB TCM（4×384 KiB）。

**K3 DT 实测（2026-12-02，`k3.dtsi`）**：

```text
tcm@00000000  compatible = "spacemit,k1-tcm"
  reg = <0x0 0x0 0x0 0x4000000>;        // 64MiB 窗口
  cluster0: 0x000000, 0x060000, 0x0c0000, 0x120000   // cpu8-11
  cluster1: 0x2000000, 0x2060000, 0x20c0000, 0x2120000 // cpu12-15
```

两个 cluster 的物理地址**不连续**；用户态 `mmap` 看到的是逻辑连续的
8 个 block（block i 在 offset i*0x60000），由内核逐块映射。TCM 归属
**A100 8–15**（每对核共享 2 个 block，即每核 384 KiB）。

**结论**：

- 每个 worker 线程最多一块 384 KiB；
- 它不是 cache，是软件管理的 scratchpad，需要显式拷贝/释放；
- 不能把整个模型权重塞进去，必须按层/tile 流式加载 + 双缓冲；
- cacheability/coherency、DMA 一致性是 Phase 0 的开放问题；
- 公开资料说 IME2 在 X100，而 TCM 明确在 A100：**IME 和 TCM 可能
  不在同一个 class**。2026-12-02 实机探针（见附录）显示 **X100 和 A100
  的 `vmadot` 都能执行**，与公开 A100 SIGILL 的说法不一致；具体是
  IME1/IME2 还是板级差异，要等 Phase 3 的数值/吞吐测试再定性。

### 2.2 IME

SpacemiT IME 是**在 RVV 寄存器模型上扩展的矩阵/点积指令**，不是 RISC-V 标准：

- 典型 `vmadot`：`C[4×4] += A[4×8] × B[4×8]ᵀ`；
- INT8 输入、INT32 累加；`vd` 必须偶数，LMUL=1，SEW=8；
- `vmadot1/2/3` 滑动窗口；`vfmadot` 浮点（工具链支持不一）；
- 汇编前缀 `smt.vmadot`；GCC/binutils 扩展 `xsmtvdot` / `xsmtvdotii`；
- 公开资料中的单核 IME2 GEMM 约 32–41 GOPS，8 核可到 ~142 GOPS
  （1024³）；相对 RVV 是数量级差距。

**关键冲突（Phase 0 必须解决）**：

| 来源 | 说法 |
|---|---|
| 仓库内厂商 Linux 实测文档 | A100（8–15）带 SpacemiT-IME，EP 在 A100 上 31–39 FPS |
| 公开 K3 IME2 逆向/实测 | `vmadot` 在 X100 0–7 有效，在 A100 上 SIGILL；A100 可能是 IME1 |
| 官方 IME spec | 定义 `vmadot`/`xsmtvdotii`，未直接回答 K3 哪个 class |

**在 Phase 0 之前，不假设 IME 在 A100。** 探针要分别测：

```c
// 伪代码：分别在 X100 / A100 上执行一条 vmadot
install_sigill_handler();
if (setjmp(jb) == 0) {
    asm volatile(".word 0x..." ::: "memory");   // vmadot
    printf("class=%d vmadot OK\n", class);
} else {
    printf("class=%d vmadot SIGILL\n", class);
}
```

同时测 `vmadot1/2/3`、`vfmadot`、INT8 结果正确性。**结果决定推理主核**：

- IME2 在 X100 → 推理主核改为 X100 0–7，A100 退到 RVV/后处理；
- A100 有 IME1、X100 有 IME2 → 两边分别测 GEMM 吞吐，选快的；
- 两边都不支持 → 暂停 IME，先做 TCM/RVV。

### 2.3 官方路线

SpacemiT 的官方 AI 部署路线（Bianbu Linux 生态）大致是：

```text
Bianbu Linux 6.18
  ├─ CONFIG_SPACEMIT_HMP：X100/A100 线程分类 + 亲和性围栏
  ├─ drivers/misc/tcm.c：/dev/tcm，8×384KiB，per-cpu block
  ├─ /dev/ai_dma：DMA 缓冲
  ├─ /proc/set_ai_thread：把线程标到 A100 8–15
  ├─ ONNX Runtime 1.24.x + libspacemit_ep.so 2.0.7
  │    └─ Spine-Runtime：调度 + TCM + IME kernels
  ├─ 厂商 model-zoo：INT8 QDQ ONNX（YOLOv8s 等）
  └─ OpenCV/MPP/V2D：前后处理
```

实测（仓库内文档，2026-11-22，Com260 IFX 8GB，YOLOv8s 640 INT8）：

| 配置 | 延迟 | FPS |
|---|---:|---:|
| A100 + SpaceMIT EP，4 threads | 25.8 ms | 38.7 |
| A100 + SpaceMIT EP，8 threads | 32.0 ms | 31.2 |
| X100 + CPU EP | 1779.8 ms | 0.56 |
| A100 + CPU EP（对照） | 3468.9 ms | 0.29 |

官方宣传的 8 核数据更高（约 59 FPS 量级），与本板 8-thread 32.8 FPS
有差距；比较时必须锁定**模型、量化、线程、时钟、前后处理**。

官方路线的核心不是“自己写算子”，而是：

1. **HMP 把 AI 线程围栏到 A100**；
2. **ORT + EP + Spine** 提供 IME/TCM 内核和算子调度；
3. **INT8 QDQ 模型** + 厂商 model-zoo；
4. **TCM 作为 per-core scratchpad**，权重 tile 流式加载；
5. **OpenCV/MPP** 做前后处理。

---

## 3. 目标与非目标

### 3.1 目标

1. K3 上 TCM 可被用户态按 `cpu_id` 分配/映射/释放，8 块 × 384 KiB。
2. ncnn 能用 TCM 做**权重 tile / 激活 tile / im2col / workspace**，
   大张量自动 fallback 到 DRAM。
3. 至少一个 IME 卷积后端（1×1 优先，3×3 次之），INT8，
   正确性对齐 RVV 路径。
4. YOLOv8n 端到端从 0.51 FPS 提升到 **3–10 FPS**；
   优化后目标 **10+ FPS**。
5. 保持 RT 线程与 AI 推理可共存，p99 抖动可测量。

### 3.2 非目标

- 不在内核里实现张量编译器/模型图执行器；
- 不直接链接厂商 glibc 的 `libspert`/`libspacemit_ep`；
- 不追求“60 TOPS 跑满”或官方宣传峰值；
- 不在 A100 上做 KVM/VMM（A100 无 H）；
- 第一阶段不做跨 VLEN 的透明迁移；
- 不保证单模型 FPS 超过厂商 EP。

---

## 4. 总体架构

```text
用户态
┌────────────────────────────────────────────────────────────┐
│  yolo-detect (ncnn)                                        │
│    ├─ TcmAllocator (per worker, cpu_id)                    │
│    ├─ ConvIME (1×1/3×3, INT8)                              │
│    └─ RVV fallback                                         │
│                         │                                  │
│  /dev/tcm  mmap 384KiB  │  /dev/ai_dma（可选）             │
├─────────────────────────┼──────────────────────────────────┤
内核                     ▼                                  │
│  tcm driver：8×384KiB，per-cpu，refcount，zero-on-free     │
│  class/affinity：X100 0–7 / A100 8–15                      │
│  AI job/QoS：TCM 配额、DMA、IRQ、观测                      │
└────────────────────────────────────────────────────────────┘
```

关键原则：

- **TCM 是显式 scratchpad**，不是透明 cache；所有放置/搬运由用户态决定；
- **IME 只在探测到支持的 class 上启用**，否则 RVV fallback；
- **内核只提供机制**（TCM/DMA/class/QoS），不实现算子；
- **按 job/线程配额**，不允许全局可写 TCM。

---

## 5. 分阶段计划

### Phase 0：探测与可行性（1 周，硬门槛）

任务：

1. **IME 探针**：X100/A100 各跑 `vmadot`、`vmadot1/2/3`、`vfmadot`，
   记录 SIGILL/结果；确认 INT8 语义与 tile 尺寸。
2. **TCM 探针**：从 FDT/内核日志确认 TCM 基址、3 MiB/8×384 KiB、
   per-cpu 映射；测 DRAM→TCM、TCM→DRAM、TCM 内 GEMM 的带宽/延迟；
   测 cacheability/coherency。
3. **工具链**：验证 `-march=rv64gcv_xsmtvdotii` 或 raw `.word` 编码；
   确认 musl 静态链接可用。
4. **ncnn profile**：逐层时间/内存，列出适合 TCM/IME 的层。

交付：

- `apps/c/k3_isa_probe.c`（SIGILL 探针 + 结果表）
- `apps/c/tcm_probe.c`（分配/映射/带宽/一致性）
- `docs/hetero/K3_TCM_IME_RESULTS.md`（实测数据）

退出标准：

- 明确 IME 在哪个 class、哪种编码可用；
- TCM 8 块可映射、可读写、可释放；
- 若 IME 不可用或 TCM 无法映射，暂停对应路线。

### Phase 1：内核 TCM 驱动 + ABI（2–3 周）

新增：

```text
driver/misc/tcm.c          // 或 kernel/mm/tcm.c
include/tcm.h
platforms/k3-riscv64/...   // FDT/reserved memory
fs/pseudofs/...            // /proc/tcm 观测
```

能力：

- 保留 3 MiB TCM，按 `cpu_id` 分 8 块；
- `/dev/tcm` + `mmap`，或 `tcm_alloc(cpu_id)` syscall；
- refcount、释放清零、进程退出/崩溃回收；
- cache/fence（若 TCM cacheable）；
- 配额/权限（先 root，后续 CAP）。

验收：

- 8 线程各拿一块，memcpy/校验正确；
- 释放后内容清零；
- 并发分配/释放无泄漏；
- 不影响 X100/VMM 路径。

### Phase 2：ncnn TCM 分配器（2–3 周）

设计：

```cpp
class TcmAllocator : public ncnn::Allocator {
public:
    TcmAllocator(int cpu_id);          // 拿到 384KiB block
    void* fastMalloc(size_t size) override;  // <= block 才走 TCM
    void fastFree(void* ptr) override;
};
```

- 每个 worker 一个 allocator，绑定自己的 `cpu_id`；
- `opt.blob_allocator` / `opt.workspace_allocator`；
- 权重不整模型放入；在 `Convolution` 前按 tile 拷入，双缓冲；
- 超过 384 KiB 或嵌套分配自动 fallback 到 DRAM。

验收：

- TCM 开/关对比，层延迟/DRAM 流量；
- 目标 **10–30%**；
- 不因 TCM 满而失败。

### Phase 3：IME 微内核（3–4 周，第二个 Gate）

先不碰 ncnn：

- `vmadot` C/asm 封装（4×8×4×8 → 4×4 INT32）；
- INT8 GEMM：A/B tile packing、K 循环、requant；
- 参考实现 vs 标量/IME 对拍；
- 对比 RVV 同尺寸 GEMM；
- 权重/激活 tile 放 TCM，测增益。

交付：

- `apps/c/ime_bench`；
- 每核 GOPS、正确性报告；
- TCM 对 IME 的增益曲线。

退出标准：

- IME ≥ **5× RVV** 同尺寸 GEMM；
- 否则先不写 ncnn 后端，回到 RVV/其他优化。

### Phase 4：ncnn IME 卷积后端（6–10 周）

顺序：

1. **1×1 conv**（YOLOv8n 大量）：im2col + IME GEMM；
2. **3×3 conv**：im2col 或直接卷积，权重预打包；
3. **INT8 量化**：ncnn `ncnn2table`/`ncnn2int8` 或厂商 QDQ；
4. **SiLU/ReLU 融合**、输出 layout、padding/stride；
5. **fallback**：不支持层走 RVV。

集成点：

```text
src/layer/riscv/convolution_ime.cpp/.h
src/layer/convolution.cpp        // capability 选择 IME/RVV
apps/c/yolo_detect.cpp           // 设置 TCM/IME option
```

线程：

- 常驻 8 worker（每核一块 TCM），per-worker futex 唤醒，
  避免此前 `TASK_MAX` 耗尽和 cond broadcast 丢唤醒；
- 任务按输出通道/空间 tile 划分；
- 不在每层现场 `pthread_create`。

验收：

- YOLOv8n 检测结果与 RVV 一致（框偏差可接受）；
- 端到端 **3–10 FPS**，目标 10+；
- 层 GFLOPS/DRAM 带宽报告。

### Phase 5：端到端调优（3–4 周）

- 8 线程 + 每线程 TCM + IME 流水；
- 双缓冲/DMA、权重预打包、算子融合；
- p50/p99、DRAM 带宽、TCM 命中、能耗；
- 文档、回归、RVV fallback CI。

---

## 6. 性能目标

| 阶段 | 指标 | 目标 |
|---|---|---|
| Phase 0 | IME/TCM 可用性 | 明确 class + 编码 |
| Phase 1 | TCM 映射/带宽 | 8 块可用，无损坏 |
| Phase 2 | TCM 对层延迟 | 10–30% |
| Phase 3 | IME GEMM | ≥5× RVV |
| Phase 4 | YOLOv8n 端到端 | 3–10 FPS |
| Phase 5 | 优化后 | 10+ FPS |
| 参考 | 厂商 EP YOLOv8s | 31–39 FPS |

注意：厂商数据是 YOLOv8s，我们是 YOLOv8n；不能直接按 FPS 横比，
必须同模型/同量化/同线程/同频率。

---

## 7. 与官方路线对比：我们能不能超过

### 7.1 官方路线强在哪

- **成熟的 IME/TCM 内核**：EP/Spine 已经调过模型、量化、tile、线程；
- **model-zoo**：INT8 QDQ 模型、前后处理、精度调优；
- **完整 Linux 生态**：OpenCV/MPP/V2D/DMA/相机；
- **团队和迭代**：我们只有一个人/几个月。

### 7.2 我们的优势

| 维度 | 官方 Linux HMP | Avatar |
|---|---|---|
| 线程分类 | `/proc/set_ai_thread` 围栏，无自动均衡 | class 是一等属性，可做准入/QoS |
| TCM | 全局 `/dev/tcm`，无配额/隔离 | per-job 配额、清零、回收、观测 |
| RT+AI | HMP 没有 QoS，RT 与 AI 互相干扰 | class-aware 调度 + RT 优先 + 尾延迟目标 |
| 多模型 | 全局 TCM，切换/隔离弱 | job/TCM 分区、模型切换、预取 |
| 启动/内存 | Linux + glibc + ORT，体积大 | 裸机 musl，启动快、footprint 小 |
| 安全 | 世界可写 TCM/DMA | capability/IOMMU/配额 |
| 零拷贝 | 可以，但层级多 | 相机→TCM→IME 可做更短路径 |

### 7.3 现实判断

- **单模型峰值 FPS**：3–5 个月内**超过厂商 EP 的概率低**。
  更现实的目标是 **接近**（比如达到 50–80%），
  或者在 YOLOv8n 这种更小模型上做到与厂商 YOLOv8s 同量级。
- **系统级指标**：**有机会超过**：
  - 1 kHz 控制环 + YOLO 的 **p99 延迟/抖动**；
  - 两个模型交替/多租户的 **TCM 隔离与切换**；
  - **启动时间、内存占用、无 glibc**；
  - **零拷贝视觉流水线**的端到端延迟；
  - **安全/配额**（TCM/DMA 不世界可写）。
- **如果目标是“单模型 FPS 必须超过官方”**：
  不建议走“ncnn + 自写 IME 后端”这条最难的路；
  更合理的是**移植官方 Spine-Runtime/EP 到 musl**，或直接用厂商 Linux，
  把 Avatar 的差异化放在调度/隔离/RT。

### 7.4 胜负手

1. **先追平 IME/TCM 内核**，再谈超过；没有 IME，FPS 差一个数量级。
2. **不要用峰值算力做结论**；用同模型/同量化/同线程的端到端数据。
3. **把 Avatar 的卖点放在混合负载**：RT + AI、p99、隔离、启动、内存。
4. **能复用的就复用**：官方 IME spec、Spine-Runtime、model-zoo；
   不要重复造 IME 编译器/量化工具。
5. **单模型目标写成“parity/close”，系统目标写成“win”**，
   否则项目会被一个不现实的 KPI 拖死。

---

## 8. 风险与开放问题

| 风险 | 影响 | 缓解 |
|---|---|---|
| IME 在 A100/X100 的归属不明 | 架构选错核 | Phase 0 SIGILL 探针 |
| TCM cacheability/coherency 不明 | 数据损坏 | Phase 0 读写/DMA 对拍 |
| 384 KiB 太小 | TCM 收益低 | tile/双缓冲；只放热数据 |
| IME INT8 语义/编码 | 结果错 | 参考实现 + 逐指令对拍 |
| ncnn 无 IME 后端 | 工作量大 | 先 1×1，再 3×3；RVV fallback |
| 量化精度 | 检测掉点 | 校准集、per-channel、混合精度 |
| 线程池/task slot | 卡死/耗尽 | 常驻 8 worker + per-worker futex |
| 厂商库 glibc | 不能直接链 | 官方 spec/raw asm；或移植 Spine |
| 单模型 KPI 不现实 | 项目失败 | 系统级 KPI + parity 目标 |

开放问题：

1. K3 的 IME2 到底在 X100 还是 A100？是否有 IME1/IME2 两代？
2. TCM 是 per-core 还是 per-cluster？是否 cacheable？DMA 是否一致？
3. `/dev/tcm` 的厂商 ABI 能否由 Avatar 重实现？是否需要 IOMMU？
4. ncnn INT8 量化与 IME tile 布局如何对齐？
5. 8 线程 TCM 分配与 cluster 亲和如何绑定？
6. 官方 model-zoo 的 QDQ 模型能否直接给 ncnn 用？

---

## 9. 参考

- [SpacemiT IME2 逆向与实测](https://raw.githubusercontent.com/rcarmo/go-pherence/refs/heads/main/docs/backends/spacemit-ime2.md)
- [SpacemiT IME 官方 spec](https://github.com/spacemit-com/riscv-ime-extension-spec)
- [Spine-Runtime](https://github.com/spacemit-com/spine-runtime)
- [LPC 2026：Heterogeneous RISC-V Cores in Linux](https://lpc.events/event/20/contributions/2479/attachments/2178/4814/LPC2026-Heterogeneous-RISC-V-Cores-in-Linux-SpacemiT-202610.pdf)
- [SpacemiT AI Matrix Extension 文档](https://www.spacemit.com/community/document/info?nodepath=ai/architecture/ime_extension.md&lang=en&anchor=chapter-7-data-layout-transformation-instructions)
- 仓库内：[HETEROGENEOUS_AI_DESIGN.md](HETEROGENEOUS_AI_DESIGN.md)、[IDEAS.md](IDEAS.md)、[K3_YOLO.md](K3_YOLO.md)


---

## 附录：Phase 1 第一版（2026-12-02，待上板）

已实现（未提交，等实机结果）：

- `include/driver/tcm.h`：K3 8×384 KiB 物理 block 表、vendor ioctl ABI。
- `fs/pseudofs/tcm_dev.c`：`/dev/tcm` 的 `TCM_IOC_INFO` / `TCM_IOC_BLOCK`。
- `kernel/linux/mm/mmap.c`：`/dev/tcm` 的逐 block mmap（cluster1 在
  0x2000000，不能按连续物理地址映射）。
- `apps/c/tcm_probe.c`：`/bin/tcm-probe`，标记 AI 后 8 个线程分别钉在
  cpu8–15，各写/读自己 block。

TFTP 文件（`build/k3-riscv64/`）：

```text
kernel_tcm.bin      2ecaf601…a59a01   585 KiB
rootfs_tcm.img      69a19e6f…361354   256 MiB（含 /bin/tcm-probe）
```

上板：

```text
tftp 0x140000000 kernel_tcm.bin
tftp 0x160000000 rootfs_tcm.img
go 0x140000000
/bin/tcm-probe
```

期望：

```text
tcm: info base=0x0 block_size=0x60000 block_num=8
tcm: block0 phys=0x0 ...
tcm: block4 phys=0x2000000 ...
tcm: PASS 8/8 blocks
```

失败时优先看：`mmap` 返回、`SIGSEGV` 的 `stval`/`pc`、以及是否只有
cluster0 能访问（说明 TCM 的 core 亲和比 DT 写的更严格）。


---

## 附录 B：Phase 1 + IME 存在性实测结果（2026-12-02）

### B.1 TCM：PASS 8/8

```text
tcm: info base=0x0 block_size=0x60000 block_num=8
tcm: block0 (want cpu8, actual cpu8) OK
...
tcm: block7 (want cpu15, actual cpu15) OK
tcm: PASS 8/8 blocks
```

验证了：

- `/dev/tcm` 的 `TCM_IOC_INFO` / `TCM_IOC_BLOCK`；
- 3 MiB 逻辑窗口 mmap（`0x50000000`）；
- cluster0（0x0）和 cluster1（0x2000000）逐 block 映射；
- 8 个 A100 worker 按 `cpu_affinity` 真正迁到 cpu8–15，各自访问自己 block。

期间修了两个内核 bug：

1. `sched_setaffinity` / `sched_getaffinity` 的 syscall 号写反了
   （riscv64 是 122 set / 123 get），导致 setaffinity 实际走 get，
   返回 128；
2. `sched_setaffinity` 里 `copy_from_user_bytes` 参数顺序反了
   （签名是 `(usrc, kdst, len)`），导致 EFAULT。

现在 `sched_setaffinity` 会解析掩码、做 class 校验、记录
`cpu_affinity`；任务 `usleep` 阻塞再唤醒后由 `sched_unblock` 按新
affinity 入队到目标核。`tcm-probe` 用 `getcpu()` 校验 actual CPU。

### B.2 IME：`vmadot` 数值对拍 PASS（X100 + A100）

```text
ime-test: x100 cpu=0 PASS (0/16 mismatches)
ime-test: a100 cpu=8 PASS (0/64 mismatches)
```

关键结论（详见 [K3_IME_PITFALLS.md](K3_IME_PITFALLS.md)）：

| 项 | X100 | A100 |
|---|---|---|
| 代际 | IME1（A60 同源） | **IME2** |
| Tile `M×K×N` | **4×8×4** | **8×16×8** |
| A/B 字节 | 32 each | **128 each** |
| C int32 | 16 | **64** |
| 载入 VL / 存 C VL | 32 / 16 | **128 / 64** |
| `vmadot` 编码 | `0xe241302b` | 同一条 |

同一条 `vmadot` 的 tile 几何由核固定；**不能假设所有核都是 4×8×4**。
公开逆向资料“IME2 在 X100、A100 SIGILL”与本板不符；官方文档和
llama.cpp arch 表是 **X100/A60=IME1、A100=IME2**，以官方 + 实机为准。

踩坑记录（对齐、编码、累加器、A100 tile）见
[K3_IME_PITFALLS.md](K3_IME_PITFALLS.md)。

### B.3 下一步（2026-12-02 bench 后修订）

bench 结果见 [K3_IME_BENCH.md](K3_IME_BENCH.md)：

- X100 8 线程 GEMM **334 GOPS**，接近线性；
- A100 8 线程只有 **137 GOPS**，4 线程后饱和；
- **IME 主算核改为 X100 0–7**；
- **TCM 暂缓主路径**（TCM 在 A100，但 A100 IME 饱和，B 放 TCM 也救不了）；
  Phase 1 的 TCM 代码保留，作为后续 A100 offload / DMA 的基础设施。

接下来：

1. **ncnn IME 卷积后端，目标 X100**：4×8×4、int8、1×1 优先；
2. 8 个 X100 worker 的线程池/输出切分；
3. int8 量化与正确性；
4. 修内核匿名 mmap 并发竞态（ncnn 多线程 malloc 依赖）；
5. TCM 主路径暂缓。
