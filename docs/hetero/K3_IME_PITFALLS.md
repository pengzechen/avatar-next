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
