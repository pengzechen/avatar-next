# ncnn IME 集成方式（项目组织）

- 日期：2026-12-02
- 状态：方案确定，开始实现
- 关联：[K3_IME_BENCH.md](K3_IME_BENCH.md)、[K3_IME_PITFALLS.md](K3_IME_PITFALLS.md)

---

## 1. 原则

1. **ncnn upstream 保持原样**，不 fork，不手改 `build/deps/ncnn`（那是构建缓存，会被 clean 掉）。
2. IME 代码作为**一等公民**放在 `lib/ncnn-ime/`，通过 **custom layer** 接入。
3. 模型用**离线 param 改写**把受支持的 `Convolution` 换成 `ConvolutionIME`；`.bin` 不变。
4. 只有 custom layer 无法解决的核心改动，才用 `patches/ncnn/` 的 patch series。
5. **主算核 X100 0–7**（4×8×4 IME），不走 A100/TCM 主路径。

---

## 2. 目录组织

```text
lib/ncnn-ime/
  include/avatar_ncnn_ime.h
  src/convolution_ime.cpp/.h   # custom layer
  src/ime_pack.cpp             # A/B tile packing
  src/ime_quant.cpp            # int8 量化/反量化/activation
  src/ime_gemm.S               # X100 raw vmadot loop
  tests/                       # pack/conv/layer 对拍
tools/
  ncnn_ime_rewrite.py          # .param 类型替换
  build_ncnn_ime.sh            # ncnn + lib + app 构建
patches/ncnn/                  # 仅核心必须改时
  0001-xxx.patch
  README.md                    # upstream commit + 顺序
apps/c/                        # bench / probe，不承载生产逻辑
```

**不推荐**：

- fork 整个 ncnn；
- `git submodule`（项目已有 submodule 踩坑史）；
- 直接改 `build/deps/ncnn`。

**ncnn 版本**：在 `tools/build_ncnn_ime.sh` 固定 commit/tag，并把版本写进
`docs` 和构建日志；完整离线复现时再考虑 vendored `third_party/ncnn/`。

---

## 3. Custom layer

类型名：`ConvolutionIME`。

```cpp
class ConvolutionIME : public ncnn::Layer {
public:
    int load_param(const ncnn::ParamDict& pd) override;   // 字段同 Convolution
    int load_model(const ncnn::ModelBin& mb) override;    // fp32 weight/bias
    int create_pipeline(const ncnn::Option& opt) override;// 量化/预打包
    int forward(const ncnn::Mat& bottom, ncnn::Mat& top, const ncnn::Option& opt) override;
};
```

app 在 `load_param` 之前注册：

```cpp
net.register_custom_layer("ConvolutionIME", ConvolutionIME_layer_creator);
```

支持的初始范围：

- `kernel_w == kernel_h == 1`
- `stride_w == stride_h == 1`
- `pad_w == pad_h == 0`
- `dilation == 1`
- `group == 1`
- `int8` 权重量化 + 输入 per-tensor 量化
- bias + ReLU/SiLU 融合

不在范围内的层保持 `Convolution`，走 ncnn 原有路径。

---

## 4. 数据流

```text
ncnn Mat (fp32, NCHW)
  → input quantize (per-tensor)
  → pack A (weights, once) / pack B (input, per forward)
  → IME 4x8x4 vmadot, int32 accumulate
  → requant: C * (w_scale[out] * x_scale) + bias
  → activation (ReLU/SiLU)
  → ncnn Mat (fp32, NCHW)
```

权重在 `create_pipeline` 里量化一次：

- per-output-channel scale：`max(abs(W[out])) / 127`；
- 打包成 A tile：`[outch/4][inch/8][4][8]`。

输入每次 forward 量化：

- per-tensor scale（先简单，后续可改 per-channel）；
- pack B tile：`[spatial/4][inch/8][4][8]`，B 是 `X^T` 的几何布局。

---

## 5. 模型改写

```text
tools/ncnn_ime_rewrite.py y8n.param y8n-ime.param
```

规则：

- 逐行解析 `type name bottom top params...`；
- 只把满足 `1x1 / s1 / p0 / g1` 的 `Convolution` 改成 `ConvolutionIME`；
- 其余行原样；
- 输出新 param，原 param 保留；
- 脚本对不支持的层打印跳过原因，保证可审计。

`.bin` 不需要改：custom layer 仍按 `Convolution` 的权重顺序读 fp32 数据。

---

## 6. 构建与链接

```text
ncnn 静态库（pinned upstream）
  + libncnn-ime.a（custom layer + kernels）
  + apps/c/yolo_detect.cpp
```

链接时 `ime_gemm.S` 随 `libncnn-ime.a` 进入；custom layer 不依赖 ncnn 私有符号，
只用 `ncnn::Layer`/`Mat`/`Option`/`ModelBin` 公共头。

如果 custom layer 不够，需要改核心：

```text
patches/ncnn/0001-convolution-ime-dispatch.patch
tools/apply_ncnn_patches.sh
```

patch 由 `git format-patch` 生成，构建脚本在 pinned checkout 上应用；
**不把改过的 ncnn 源树提交进仓库**。

---

## 7. 线程与执行类

- 目标 X100 0–7；
- app 不写 `/proc/set_ai_thread`（那是 A100）；
- `ConvolutionIME` 内部按输出通道/空间切分，用 8 个 X100 worker；
- 线程池优先复用 persistent worker，避免每层 `pthread_create`；
- 每个 worker 用 `sched_setaffinity` + 阻塞唤醒固定到 cpu0–7；
- 匿名 mmap 并发竞态修好之前，ncnn 多线程 `malloc` 不能直接在 worker 里跑；
  先由主线程预分配或先修内核。

---

## 8. 测试

1. **pack/kernel 单测**：`ime-conv1x1` 对拍标量；
2. **custom layer 单层**：一个 1×1 conv 的 ncnn param，和 ncnn 原
   `Convolution` 对拍（fp32 误差容限）；
3. **YOLOv8n 整网**：`y8n-ime.param` + 原 bin，检测结果/框偏差；
4. **性能**：单层 GOPS、整网 FPS、pack 占比；
5. **回归**：不改 ncnn 的 fp32 路径仍能跑。

---

## 9. 许可证

- ncnn：BSD-3-Clause，保留版权；
- `lib/ncnn-ime`：与项目一致 MIT/BSD；
- YOLOv8 权重：AGPL-3.0，商用需单独评估。

---

## 10. 落地顺序

1. ✅ pack 按空间 block 重排（0.913 → 0.05 ms，并行 max）；
2. ✅ 8 个 X100 worker 的 conv1x1（39 → 243–246 GOPS）；
3. **下一步：`ConvolutionIME` 1×1 custom layer**；
4. 单层对拍 → YOLOv8n 整网；
5. 3×3 卷积；
6. 再评估 TCM/其他后端。

已知内核侧阻塞项（进 ncnn 前处理）：

- pthread 退出/`pthread_join` 的 `pc=0` SIGSEGV（bench 用 detach+`_exit` 规避）；
- 匿名 mmap 并发竞态（bench 用主线程预分配规避）。

ncnn 的 persistent worker 生命周期不能靠 `_exit` 规避，需在接 ncnn 前
把这两个内核问题修掉，或至少让 worker 池只创建一次、不在每个模型
forward 后销毁。

---

## 11. 第一版实机结果（2026-12-02）

```text
/bin/yolo-ime /models/y8n-ime.param /models/y8n.bin /models/bus.ppm 1 1

yolo: IME model, stay on X100
yolo: IME mode (ConvolutionIME), X100
yolo: warmup 0 550.01 ms
yolo: warmup 1 513.52 ms
yolo: iter 0 505.31 ms fps=1.98 objects=5
yolo: person 0.879 [109 235 115 301]
yolo: person 0.878 [211 241 71 265]
yolo: person 0.849 [477 223 83 298]
yolo: bus    0.840 [97 135 452 322]
yolo: person 0.321 [79 327 36 185]
```

对照基线：A100 + ncnn fp32 单线程 **1975 ms / 0.51 FPS**。
第一版 1×1 IME（24/63 层，单线程，3×3 仍走 ncnn X100）已经到
**505 ms / 1.98 FPS**，约 **4×**；检测框和原模型基本一致
（1–2 px 偏差来自层内 int8 量化）。

## 12. 下一步

1. **profile**：24 个 1×1 IME 层 vs 39 个 3×3 ncnn 层各占多少；
2. **8 个 X100 persistent worker** 接进 `ConvolutionIME`；
3. **3×3 IME**（4×8×4 的 slide 变体或 im2col+GEMM）；
4. 量化校准/精度（当前是 per-tensor 输入 + per-channel 权重，无校准集）；
5. 内核侧两个已知问题（pthread 退出、匿名 mmap）在 ncnn 多线程前处理。
