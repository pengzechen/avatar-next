# K3 AI 算子库路线（k3-ai-ops）

- 分支：`k3-ai-ops`
- 基点：`08c1be8`（IME 1x1 conv 稳定，8 线程 243–246 GOPS）
- 目标：先把可复用的算子做出来，不把精力绑在 YOLO 整网上。

## 1. 和 k3-ai 分支的关系

`k3-ai` 上还有 ncnn 集成 / 3x3 im2col / slide 测试的 WIP；本分支从 `08c1be8`
重新开始，只做算子。

## 2. 目录

当前原型仍在 `apps/c/`：

```text
apps/c/ime_conv3x3.c   3x3 int8 conv（fused block + 标准 vmadot）
apps/c/ime_conv1x1.c   1x1 conv 原型
apps/c/ime_gemm.c      GEMM
apps/c/ime_test.c      tile 数值对拍
apps/c/ime_vmadot.S    X100/A100 tile kernel
```

稳定后抽到：

```text
lib/ai-ops/
  include/ai_ops.h
  src/conv.c
  src/activation.c
  src/pool.c
  src/softmax.c
  tests/
```

## 3. 算子优先级

1. **conv3x3 int8**（当前）
   - 3x3, stride 1/2, pad 0/1；
   - fused block：A 只在 block 内展开，不落整层 im2col；
   - 标准 `vmadot`，X100 支持；
   - 后续加 bias/activation/scale。
2. **activation**
   - ReLU / SiLU / GELU；
   - RVV 向量化；
   - 输入/输出 float32，后续 int8 requant。
3. **pool2d**
   - max / average；
   - stride / pad；
   - RVV。
4. **softmax / layernorm**
   - 面向 transformer/LLM；
   - 数值稳定版本（max 减）。
5. **concat / elementwise add/mul**
   - 内存布局和 stride 支持；
   - 后续融合。
6. **matmul/GEMM**
   - 已有 tile GEMM，补公开 API 和 shape 检查；
   - 1x1 conv 可复用。
7. **quantize/dequantize**
   - per-tensor / per-channel；
   - 为 conv/GEMM 提供统一入口。

## 4. API 约定（草案）

- 输入 int8（conv/GEMM），int32 累加；
- 权重预打包（pack）与计算分离，pack 一次；
- workspace 显式传入，避免算子内部 malloc；
- 每个算子带 `reference` 对拍和 board benchmark；
- 先单线程正确，再按 block 并行；
- 不依赖 ncnn，后续再由 custom layer 包装。

## 5. 当前 3x3 实现

```text
每个输出行、每 4 个输出列：
  A = [9 tap][kt][4 空间][8 通道]
  B = [outch block][9 tap][kt][4 outch][8 通道]
  C = 4x4 int32
  ime_gemm_tile_x100(A, B, C, 9*ktiles)
```

- A 在 block 内拼，大小 `9*ktiles*32` 字节；
- 权重 B 在 `pack_weight` 时一次打好；
- 尾部输出列补零，不写越界；
- 支持 stride 1/2、pad 0/1。

这不是 im2col 整层展开，也不是 slide（slide 在 K3 上 illegal）。

---

## 6. 实测结果（2026-12-02）

### 1x1 int8 conv

```text
1T: 39 GMAC/s
8T: 243–246 GMAC/s
```

### 3x3 int8 conv（64x64x64）

```text
1T: conv 5.237 ms, 28.83 GMAC/s
8T: conv 0.750 ms, 201–206 GMAC/s
    prepack 0.123 ms, layer 0.873 ms
```

8T 并行方式：

- 输入按行切 8 份，各自做 NCHW -> padded NHWC；
- barrier 后各自做 8 行 3x3；
- 每 worker 自己的 A/C scratch；
- 权重和 xpad 只读共享。

### A100 3x3（8x16x8）

```text
prepack 2.400 ms
conv   13.397 ms
11.27 GMAC/s
```

A100 的 8x16x8 tile 单指令 1024 MAC，但 3x3 只有 11.27 GMAC/s，
明显低于 X100 的 28.83/201；3x3 继续用 X100。

## 7. YOLOv8n 640 的卷积操作分布

按 ncnn `y8n.param` 做 shape 传播统计（输入 640x640x3）：

```text
卷积层总数        63
1x1 卷积          24 层, 0.835 GMAC (19.1%)
3x3 卷积          39 层, 3.536 GMAC (80.9%)
合计 conv MAC     4.371 GMAC
合计 conv FLOP    8.743 GFLOP
```

所有卷积都是 1x1 或 3x3，所以两者合计 100%。

其他层（按元素数，不是 MAC）：

```text
Swish     13.888 M elements
Concat    10.477 M
Slice      2.458 M
BinaryOp   1.075 M
Interp     1.229 M
Pooling    0.221 M（已乘 5x5）
```

这些是访存/激活，FLOP 远小于 8.7 GFLOP 的卷积主体。

结论：**3x3 占 80.9% 的卷积 MAC**，是 YOLO 加速的第一优先级；
1x1 只占 19.1%，而且已经用 IME 加速过。
