# K3 IME GEMM 基准结果与主算核决策

- 日期：2026-12-02
- 平台：K3 CoM260 IFX，Avatar OS `k3-ai`
- 关联：[K3_IME_PITFALLS.md](K3_IME_PITFALLS.md)、[K3_TCM_IME_PLAN.md](K3_TCM_IME_PLAN.md)

---

## 1. 基准设计

两个层次：

1. **tile streaming（`ime-bench`）**
   连续处理预打包 tile，每个 tile 都清累加器、写 C。
   用来测“最坏情况下的读写带宽”。

2. **GEMM（`ime-gemm`）**
   M=N=K=512；每个输出 tile 只清一次累加器，沿 K 循环 `ktiles`
   次 `vmadot`，最后只写一次 C。
   更接近真实卷积/GEMM 的 K 累加。

两者都不含 im2col、量化、前后处理；A/B 是预打包的 tile 布局。

---

## 2. Tile streaming：DRAM 先到顶

| 配置 | 单核 | 4 线程 | 8 线程 |
|---|---:|---:|---:|
| X100 | 10.37 GOPS | 15.11 | 19.03 |
| A100 | 31.56 GOPS | 42.82 | 41.15 |

按字节算：

- X100 8：2.1M tiles × 128 B ≈ 268 MB / 14.1 ms ≈ **19 GB/s**
- A100 8：1.05M tiles × 512 B ≈ 537 MB / 26.1 ms ≈ **20.6 GB/s**

两条都撞在 **~20 GB/s**。A100 8 线程甚至低于 4 线程，是典型带宽饱和。
这个 bench 的 C 每 tile 写 256 B（A100），把 C 写带宽放大了，不能代表
真实 GEMM。

---

## 3. GEMM（K 累加，C 只写一次）

| 配置 | 1 线程 | 2 线程 | 4 线程 | 8 线程 |
|---|---:|---:|---:|---:|
| **X100 4×8×4** | 44.82 | 89.64 | 167.00 | **334.11** |
| **A100 8×16×8** | 42.45 | 80.93 | 123.47 | **137.18** |

### X100

- 单核 ~42–45 GOPS；
- 8 线程 **334 GOPS**，接近 **8× 线性**；
- 8 个核各自有 IME，互不抢。

### A100

- 单核 ~42.5 GOPS，和 X100 接近；
- 2 线程 80.9（~2×）；
- 4 线程 123.5（~3×）；
- 8 线程 137.2（~3.2×），**明显饱和**；
- 8 线程每核只有 ~17 GOPS，说明 A100 的 IME 不是“每核独立 8×”，
  更像 cluster/共享资源受限；这也和厂商 EP“4 threads 比 8 threads 快”
  的实测趋势一致。

---

## 4. 决策：IME 主算核用 X100，不用 A100

| 维度 | X100 | A100 |
|---|---|---|
| 单核 GEMM | 44.8 GOPS | 42.5 GOPS |
| 8 线程 GEMM | **334 GOPS** | 137 GOPS |
| 扩展性 | 接近线性 | 4 线程后饱和 |
| TCM | 无 | 有（8×384 KiB） |
| 结论 | **主算核** | 暂不做 IME 主算核 |

**TCM 的定位要改**：

- TCM Phase 1 已经跑通（8/8 block、per-core 映射、affinity）；
- 但 TCM 在 A100，而 A100 的 IME 8 线程只有 137 GOPS，远低于 X100 的 334；
- 把 B 权重放 A100 TCM 也救不了 A100 的 IME 饱和；
- 因此 **TCM 不在 ncnn IME 的主路径上**，保留为后续 A100
  offload / 非 IME 场景（DMA、scratchpad、未来 pipeline）的基础设施。

**这也解释了为什么 Avatar 有机会**：厂商 HMP 把 AI 线程围栏在 A100，
但在这块板子上 **X100 的 IME 聚合吞吐反而更高**；Avatar 的 class
模型可以显式选择 X100 做 IME 计算。

---

## 5. 下一步

1. **ncnn IME 卷积后端，目标 X100 0–7**：
   - 4×8×4 tile，int8；
   - 1×1 conv 优先，3×3 次之；
   - im2col + IME GEMM，或直接卷积复用；
   - 权重/激活预打包。
2. **线程池**：8 个 X100 worker，按输出通道/空间切分；
3. **量化**：ncnn int8（或等价 QDQ），校准；
4. **TCM**：暂缓主路径，Phase 1 代码保留；
5. **内核匿名 mmap 并发竞态**：ncnn 多线程 malloc 前必须修。

## 6. 复现

```sh
ime-gemm x100 1
ime-gemm x100 8
ime-gemm a100 1
ime-gemm a100 8
```

## 7. 参考

- [K3_IME_PITFALLS.md](K3_IME_PITFALLS.md)
- [K3_TCM_IME_PLAN.md](K3_TCM_IME_PLAN.md)
- [SpacemiT 官方 IME 文档](https://github.com/spacemit-com/docs-ai/blob/main/en/architecture/ime_extension.md)

---

## 8. 1×1 conv 原型（2026-12-02）

`ime-conv1x1`：W[64][64] × X[64][4096]，int8，X100 4×8×4。

```text
ime-conv1x1: correctness PASS (0 mismatches)
ime-conv1x1: pack 0.913 ms  (A+B 260.0 KiB, 0.3 GB/s)
ime-conv1x1: kernel 0.425 ms  39.45 GOPS
```

- 映射：A = W[4][8]，B = X^T[4 空间][8 通道]，C = 4×4 int32；
- correctness 与标量参考 0 mismatch；
- kernel 39.45 GOPS，和 GEMM 单核 44.8 同量级；
- **pack 是下一个瓶颈**：260 KiB 用 0.913 ms，只有 0.3 GB/s。

pack 慢的原因不是算术，而是 **NCHW 布局**：

- 当前按 `jt`（4 个空间点）外层循环，每个 tile 从 8 个通道各读 4 字节；
- 每个通道地址相隔 N=4096，8 次读落在 8 条不同 cache line；
- 一个 32 B 的 B tile 实际拉进 ~512 B，放大 16×。

下一步 pack 必须按 **空间 block** 重排（例如一次 16/32 个空间点），
让每个通道的 cache line 被多个 tile 复用；否则 ncnn 的 1×1 层会被
pack 吃掉，而不是 IME。

---

## 9. 1×1 conv 最终稳定结果（2026-12-02）

```text
ime-conv1x1 8（连续 3 次）
  correctness cpu=0 PASS
  pack（并行 max）    0.044–0.051 ms
  kernel wall         0.068–0.069 ms
  kernel total        243.0–245.8 GOPS
  layer pack+kernel   0.112–0.120 ms

ime-conv1x1 1
  kernel 39.0 GOPS
  pack   0.243 ms
```

- pack 从 0.913 降到 0.05 ms（并行 max），达标；
- kernel 从 39 单核到 243–246（8 线程），接近 250 目标；
- 细节与踩坑见 [K3_IME_PITFALLS.md](K3_IME_PITFALLS.md) §10。

---

## 10. ncnn 1×1 IME 整网结果（2026-12-02）

`y8n-ime.param`：24 个 1×1 Convolution 换成 ConvolutionIME，
39 个 3×3 保持 ncnn；X100，单线程。

```text
baseline A100 ncnn fp32 : 1975 ms / 0.51 FPS
1x1 IME X100 single     :  505 ms / 1.98 FPS  (约 4x)
```

检测框基本一致（person 0.879/0.878/0.849、bus 0.840）。
