# K3 IME `vmadot` 踩坑记录与数值对拍结果

- 日期：2026-12-02
- 平台：SpacemiT K3 CoM260 IFX，Avatar OS `k3-ai`
- 结论：**X100 和 A100 的 `vmadot` 数值对拍都 PASS**
  - X100：`4×8×4`，K=8，16 个 int32，**PASS 0/16 mismatches**
  - A100：`8×16×8`，K=16，64 个 int32，**PASS 0/64 mismatches**
- 关联：[K3_TCM_IME_PLAN.md](K3_TCM_IME_PLAN.md)

---

## 1. 先记住这张表

| 项 | X100（K3） | A100（K3） |
|---|---|---|
| 矩阵扩展代际 | IME1（A60 同源） | **IME2** |
| VLEN | 256 | **1024** |
| λ（lambda） | 2 | **4** |
| Tile `M×K×N` | **4×8×4** | **8×16×8** |
| A/B tile | 32 B each | **128 B each** |
| C tile | 16×int32 = 64 B | **64×int32 = 256 B** |
| `MUL_C` | 2（v0/v1） | 2（v0/v1） |
| `vmadot` 编码 | `0xe241302b` | **同一条编码** |
| 载入 VL（e8,m1） | 32 | **128** |
| 存 C VL（e32,m2） | 16 | **64** |

**同一条 `vmadot` 指令，tile 几何由核的固定参数决定。** 软件不能假设所有核都是 4×8×4；在 K3 上必须按当前 CPU 选择 tile。

> 公开逆向资料 `go-pherence/spacemit-ime2` 说 IME2 在 X100、A100 会 SIGILL；
> 这与本板实测不符。官方文档和 llama.cpp 的 arch 表是：
> **X100/A60 → IME1，A100 → IME2**。以官方文档 + 实机为准。
> 官方文档：<https://github.com/spacemit-com/docs-ai/blob/main/en/architecture/ime_extension.md>

---

## 2. 指令编码（全部 `.word`，函数入口 4 字节对齐）

```text
vsetvli t1, t0, e8,  m1, ta, ma   0x0c02f357
vsetvli t1, t0, e32, m2, ta, ma   0x0d12f357
vle8.v  v2, (a0)                  0x02050107
vle8.v  v4, (a1)                  0x02058207
vmadot  v0, v2, v4                0xe241302b
vse32.v v0, (a2)                  0x02066027
vxor.vv v0, v0, v0                0x2e000057
```

运行时只需要改 `t0`（AVL）：

```text
X100:  load t0=32,  store/zero t0=16
A100:  load t0=128, store/zero t0=64
```

---

## 3. 踩过的坑

### 坑 1：C inline asm 的 `.align 3` 会在函数中间填 0x0000

**症状**

```text
[exception] sync: code=2 pc=0x10026b6 stval=0x0
```

`pc` 是 **2 mod 4**，反汇编是：

```text
10026b2: vle8.v v4, (a2)
10026b6: 0000          ← .align 3 填的 2 字节
10026b8: vmadot ...
```

执行流没有跳过 padding，直接踩进 `0x0000`，illegal instruction。

**根因**

K3 要求向量指令 **4 字节对齐**；C inline asm 里用 `.align 3` 是在指令流中间插 padding，而且 Clang 的 padding 是 0，不是可执行 NOP。

**修复**

- 把 `vmadot` 移到独立 `.S`；
- 在**函数入口** `.align 3`；
- `.option norvc`；
- 所有向量指令用 `.word`，保证 4 字节。

### 坑 2：`vle8.v` 的 base 已经包含 a0

`0x02050007` 不是“rs1=0”，而是：

```text
0x02050007 = vle8.v vN, (a0)
```

所以：

```text
vle8.v v2,(a0) = 0x02050007 | (2<<7)              = 0x02050107
vle8.v v4,(a1) = 0x02050007 | (4<<7) | (1<<15)    = 0x02058207
vse32.v v0,(a2)= 0x02050027 | (6<<12) | (2<<15)   = 0x02066027
```

我一开始把 a0 的 base 又加了一遍完整 rs1，`vle8.v v4,(a1)` 实际变成
rs1=x21，从内容为 `0xc` 的寄存器取地址，于是：

```text
user page fault sig=SIGSEGV pc=...27ac va=0xc
```

### 坑 3：`vmadot` 是累加，不是覆盖写

**症状**

- X100：只有 `C[0]` 多 15，其余 15 个全对；
- A100：16/16 全错。

**根因**

`vmadot` 语义是 `C ← C + A×B^T`，必须先把 v0/v1 清零。X100 的 v0[0] 初值恰好是 15；A100 的 v0/v1 是整组垃圾。

**修复**

```text
vsetvli t1, t0, e32, m2, ta, ma
vxor.vv v0, v0, v0
```

### 坑 4：`vxor.vv` 的编码不要手算

我手算的是 `0x32000057`，Zig 汇编器实际是：

```text
vxor.vv v0,v0,v0 = 0x2e000057
```

凡是能用汇编器核对的编码，先让汇编器生成再抄，不要凭 funct6 记忆。

### 坑 5：A100 不是 4×8×4

在 A100 上照搬 X100 的 4×8×4：

- 只装 32 B A/B；
- 只存 16 个 int32；
- 结果 16/16 全错。

A100 的 `Xsmti8i32mm` 固定是 **8×16×8**：

- A/B 各 **128 B**（一个 1024-bit 寄存器）；
- C **64 个 int32**（v0/v1 两个寄存器）；
- 载入 `VL=128`，存 C `VL=64`。

### 坑 6：B 的布局是“B^T 的几何布局”

官方语义：

```text
C ← A × B^T + C
```

- A、C 行主序；
- `vs2` 持有 **B^T** 的几何布局；
- 软件不需要显式转置 B。

对 8×16 A/B，测试里的标量参考是：

```text
C[i][j] = sum(k=0..15) A[i*16+k] * B[j*16+k]
```

X100 的 4×8 版本同理。这个布局在 X100 上 15/16 对、修累加器后 16/16 对，证明理解正确。

### 坑 7：TCM 的 3 MiB 不是连续的

- cluster0：`0x0..0x180000`（4×384 KiB）；
- cluster1：`0x2000000..0x2180000`（4×384 KiB）；
- 用户态看到的是逻辑连续的 8 个 block，内核必须逐 block 映射。

`/dev/tcm` 的 `TCM_IOC_BLOCK` 返回物理地址；不要用 `base + i*block_size` 当物理地址。

### 坑 8：TCM 是 per-core 的，且主线程在 X100

`tcm-probe` 第一次在主线程序 `pin cpu8`，失败：

```text
pin failed rc=128 errno=0
```

根因不是 TCM，而是两个内核 bug：

1. riscv64 的 `sched_setaffinity=122`、`sched_getaffinity=123` 写反了；
   setaffinity 实际走 get，返回 128；
2. `sched_setaffinity` 里 `copy_from_user_bytes(tmp, umask, len)` 参数
   顺序反了（签名是 `usrc, kdst, len`），返回 EFAULT。

修完后还需让任务真正迁移：`sched_setaffinity` 只记录 `cpu_affinity`，
任务要阻塞再唤醒，`sched_unblock` 才会按新 affinity 入队。所以探针里
`sched_setaffinity` 后 `usleep(20ms)`，再用 `getcpu()` 校验实际 CPU。

### 坑 9：非法指令会让内核信号投递路径也崩

用户态 illegal instruction 后，内核尝试投递 SIGILL 时又踩到
`0x70000000` / `0x30803000` 的坏栈，打出 kernel `Load PF`。
这不是 TCM 的问题，根因还是上面的对齐/编码；修好后不再出现。
但“用户态非法指令 → 内核信号投递崩溃”本身是个待查的健壮性问题，
后续单独修。

---

## 4. 复现方式

```sh
# 编译（Zig clang 18 负责 C 和 .S；vmadot 全是 raw .word）
build/deps/zig-cc -O2 -static -pthread \
    apps/c/ime_test.c apps/c/ime_vmadot.S \
    -o build/k3-riscv64/ime-test

# 注入 AI rootfs（仅当前调试用；正式构建后面再收进 make）
debugfs -w -R "rm /bin/ime-test" build/k3-riscv64/rootfs-riscv64.img
debugfs -w -R "write build/k3-riscv64/ime-test /bin/ime-test" build/k3-riscv64/rootfs-riscv64.img
debugfs -w -R "sif /bin/ime-test mode 0100755" build/k3-riscv64/rootfs-riscv64.img

# 板上
/bin/ime-test x100
/bin/ime-test a100
```

结果：

```text
ime-test: x100 cpu=0 PASS (0/16 mismatches)
ime-test: a100 cpu=8 PASS (0/64 mismatches)
```

---

## 5. 下一步

1. **写 bench**：X100 4×8×4 和 A100 8×16×8 两套 tile，
   分别测单核 GOPS、多核 GOPS、TCM staging 后的 GOPS；
2. 根据 bench 决定 IME 主算核（A100 与 TCM 同核，优先；若 X100 明显更快，
   再设计跨 cluster 数据流）；
3. 然后进 ncnn 的 TCM allocator / IME conv 后端。

## 6. 参考

- [SpacemiT 官方 IME 文档](https://github.com/spacemit-com/docs-ai/blob/main/en/architecture/ime_extension.md)
- [SpacemiT IME spec](https://github.com/spacemit-com/riscv-ime-extension-spec)
- [K3_TCM_IME_PLAN.md](K3_TCM_IME_PLAN.md)

---

## 10. 1×1 conv benchmark 的坑（2026-12-02）

### 坑 10：总 GOPS 公式把 worker 数乘错

`ime-conv1x1` 最初按 `it` 切分，每个 worker 只做 1/8 的 tile，但 total 用了：

```text
macs * ok / wall
```

于是打印出 **976 GOPS**。实际每个 worker 只算了一部分，正确是
`macs / wall`（全部 worker 合起来覆盖完整矩阵），第一次修正后是 **122.6**。

### 坑 11：按输出通道切分导致 B 被 8 个 worker 各读一遍

按 `it` 切分时，每个 worker 为了自己的输出通道，都要读**全部 B（输入）**：

```text
8 个 worker × 256 KiB B = 2 MiB 重复读
```

改为按**空间 `jt` 切分**：

- 每个 worker 只读自己那 128 个 jt 的 B（32 KiB）；
- A（权重）只有 4 KiB，共享；
- 总 B 读从 8× 降到 1×；
- 内核从 122 提到 **189**，main-as-worker 后到 **235**。

### 坑 12：main + 8 worker = 9 个线程抢 8 个核

一开始 main 只负责 barrier，创建 8 个 worker（cpu0–7）。
但 main 也在 X100 上自旋，和 worker0 抢 CPU0：

```text
per-worker 0.055 ms，wall 0.088 ms
```

改成 **7 个 helper + main 自己算 jt[0,128)** 后：

```text
wall 0.071 ms → 235 GOPS
```

### 坑 13：NCHW pack B 的 cache line 放大

最初每 4 个空间点一个 tile，每个 tile 从 8 个通道各读 4 字节，
8 次读落在 8 条不同 cache line：

```text
32 B 的 B tile 实际拉进 ~512 B，放大 16×
260 KiB pack 用 0.913 ms，0.3 GB/s
```

优化：

1. 按 64 个空间 tile 一块处理，每个通道读 256 B；
2. 每个通道一次 32-bit load，拼 4 个 uint64 写 B；
3. pack 按 worker 的 jt 范围并行。

结果：

```text
0.913 → 0.504 → 0.240 → 0.044–0.051 ms（并行 max）
5–6 GB/s
```

### 坑 14：`csrw vstart, zero` 放进 per-tile 热路径

为了修“第二次运行 correctness 失败”，在每个 `ime_gemm_tile_x100`
入口加了：

```text
csrw vstart, zero
```

但它是**每个输出 tile 调一次**，8 线程每 worker 约 2000 次，CSR 写 +
序列化把 kernel 从 0.055 拖到 0.080 ms。

改为：

- 新增 `ime_vstart_zero()`；
- 只在每个 worker 的 `run_ime_jt_range` 开头调用一次；
- per-tile 里不再写 vstart。

correctness 保持 PASS，kernel 回到 0.054–0.057 ms/worker。

### 坑 15：8 线程 bench 结束后 `pc=0 / ra=0` SIGSEGV

现象：

```text
pc=0x0 ra=0x0 sp=0x6ffff940
...
nanosleep / 一堆 sched_yield / SIGSEGV
```

发生在 bench 打印完之后，**不是 IME 计算错**。
高度怀疑内核 pthread 退出/栈复用路径：`pthread_join` 或 libc 线程清理
时返回地址被清成 0。

临时规避：

- helper 线程 `pthread_detach`，不再 join；
- bench 打印完直接 `_exit(0)`，不返回 libc 清理；
- 进程由 `exit_group` 收尾。

**这是 workaround，不是修复**。长期要做 ncnn persistent worker，就必须
单独查内核线程退出/栈复用路径。

### 坑 16：匿名 mmap 并发竞态

两个线程同时 `mmap` 匿名区会拿到同一个 VA：

```text
[mmap] anon non-fixed overlaps existing PTE
```

bench 已改为**主线程预分配所有缓冲**绕开；ncnn 多线程 `malloc` 前必须
修内核的 `mmap_next` 原子预约。

---

## 11. 当前稳定结果（2026-12-02）

连续 3 次 `ime-conv1x1 8`：

```text
correctness cpu=0 PASS
pack（并行 max）   0.044–0.051 ms
kernel wall        0.068–0.069 ms
kernel total       243.0–245.8 GOPS
layer（pack+kernel）0.112–0.120 ms
```

单线程：

```text
kernel 39.0 GOPS
pack   0.243 ms
```

结论：

- pack 目标 <0.1 ms 已达成（并行 max）；
- kernel 目标 250–300 GOPS，当前 243–246，差 2–3%；
- 1×1 conv 的 layout/kernel/并行/pack 已足以进 ncnn custom layer。
