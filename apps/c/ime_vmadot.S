/*
   SPDX-License-Identifier: MIT

   apps/c/ime_vmadot.S — 单个 vmadot 4x8x4x8 tile

   C 原型：
     void ime_vmadot_tile(const int8_t *a, const int8_t *b, int32_t *c);

   a: A[4][8] 行主序 int8
   b: B[4][8] 行主序 int8
   c: C[4][4] 行主序 int32 = A * B^T

   全部用 .word 手写，避免 Zig/GCC 11 的汇编器对 RVV 1.0/IME 的支持差异。
   单独放在 .S 里并在函数入口 .align 3：K3 要求向量指令 4 字节对齐；
   C inline asm 的 .align 会在函数中间填 0x0000，执行流踩进去就是
   illegal instruction（2026-12-02 实测 pc=...26b6）。

   编码：
     vsetvli t1, t0, e32, m2, ta, ma  0x0d12f357
     vxor.vv v0, v0, v0               0x2e000057   // 清空 4x4 int32 累加器
     vsetvli t1, t0, e8, m1, ta, ma   0x0c02f357
     vle8.v  v2, (a0)                 0x02050107
     vle8.v  v4, (a1)                 0x02058207
     vmadot  v0, v2, v4               0xe241302b
     vsetvli t1, t0, e32, m2, ta, ma  0x0d12f357
     vse32.v v0, (a2)                 0x02066027
*/

    .section .text
    .option norvc
    .option norelax

    .align 3
    .globl ime_vmadot_tile
    .type ime_vmadot_tile, @function
ime_vmadot_tile:
    li      t0, 16
    .word   0x0d12f357              /* vsetvli t1, t0, e32, m2, ta, ma */
    .word   0x2e000057              /* vxor.vv v0, v0, v0 (清累加器) */
    li      t0, 32
    .word   0x0c02f357              /* vsetvli t1, t0, e8, m1, ta, ma */
    .word   0x02050107              /* vle8.v  v2, (a0) */
    .word   0x02058207              /* vle8.v  v4, (a1) */
    .word   0xe241302b              /* vmadot  v0, v2, v4 (ss) */
    li      t0, 16
    .word   0x0d12f357              /* vsetvli t1, t0, e32, m2, ta, ma */
    .word   0x02066027              /* vse32.v v0, (a2) */
    ret
    .size ime_vmadot_tile, .-ime_vmadot_tile

/*
   A100 (K3) 的 Xsmti8i32mm tile 是 8x16x8（VLEN=1024, λ=4, W=4, LMUL=1）：
     A[8][16] int8, B[8][16] int8, C[8][8] int32
     C[i][j] = sum(k=0..15) A[i][k] * B[j][k]

   输入 A/B 各 128 字节 = 1 个 1024-bit 向量寄存器；
   C 64 个 int32 = 256 字节 = 2 个向量寄存器（MUL_C=2）。
*/
    .align 3
    .globl ime_vmadot_tile_a100
    .type ime_vmadot_tile_a100, @function
ime_vmadot_tile_a100:
    li      t0, 64
    .word   0x0d12f357              /* vsetvli t1, t0, e32, m2, ta, ma */
    .word   0x2e000057              /* vxor.vv v0, v0, v0 */
    li      t0, 128
    .word   0x0c02f357              /* vsetvli t1, t0, e8, m1, ta, ma */
    .word   0x02050107              /* vle8.v  v2, (a0) */
    .word   0x02058207              /* vle8.v  v4, (a1) */
    .word   0xe241302b              /* vmadot  v0, v2, v4 (ss) */
    li      t0, 64
    .word   0x0d12f357              /* vsetvli t1, t0, e32, m2, ta, ma */
    .word   0x02066027              /* vse32.v v0, (a2) */
    ret
    .size ime_vmadot_tile_a100, .-ime_vmadot_tile_a100

/*
   Bench loops：连续处理 ntiles 个已打包的 tile。
   x100: A/B 32B/tile, C 64B/tile, 128 MAC/tile
   a100: A/B 128B/tile, C 256B/tile, 1024 MAC/tile
*/
    .align 3
    .globl ime_tile_loop_x100
    .type ime_tile_loop_x100, @function
ime_tile_loop_x100:
    beqz    a3, 2f
1:
    li      t0, 16
    .word   0x0d12f357              /* vsetvli e32,m2 */
    .word   0x2e000057              /* vxor.vv v0,v0,v0 */
    li      t0, 32
    .word   0x0c02f357              /* vsetvli e8,m1 */
    .word   0x02050107              /* vle8.v v2,(a0) */
    .word   0x02058207              /* vle8.v v4,(a1) */
    .word   0xe241302b              /* vmadot v0,v2,v4 */
    li      t0, 16
    .word   0x0d12f357              /* vsetvli e32,m2 */
    .word   0x02066027              /* vse32.v v0,(a2) */
    addi    a0, a0, 32
    addi    a1, a1, 32
    addi    a2, a2, 64
    addi    a3, a3, -1
    bnez    a3, 1b
2:
    ret
    .size ime_tile_loop_x100, .-ime_tile_loop_x100

    .align 3
    .globl ime_tile_loop_a100
    .type ime_tile_loop_a100, @function
ime_tile_loop_a100:
    beqz    a3, 4f
3:
    li      t0, 64
    .word   0x0d12f357              /* vsetvli e32,m2 */
    .word   0x2e000057              /* vxor.vv v0,v0,v0 */
    li      t0, 128
    .word   0x0c02f357              /* vsetvli e8,m1 */
    .word   0x02050107              /* vle8.v v2,(a0) */
    .word   0x02058207              /* vle8.v v4,(a1) */
    .word   0xe241302b              /* vmadot v0,v2,v4 */
    li      t0, 64
    .word   0x0d12f357              /* vsetvli e32,m2 */
    .word   0x02066027              /* vse32.v v0,(a2) */
    addi    a0, a0, 128
    addi    a1, a1, 128
    addi    a2, a2, 256
    addi    a3, a3, -1
    bnez    a3, 3b
4:
    ret
    .size ime_tile_loop_a100, .-ime_tile_loop_a100

/*
   GEMM 单输出 tile 的 K 累加内核：
   一个输出 tile 只清一次 v0/v1、循环 K 个 tile 做 vmadot、最后写一次 C。
   A/B 是预打包的 ktiles 个连续 tile。
   x100: A/B 32B, C 64B, K tile 8
   a100: A/B 128B, C 256B, K tile 16
*/
    .align 3
    .globl ime_gemm_tile_x100
    .type ime_gemm_tile_x100, @function
ime_gemm_tile_x100:
    li      t0, 16
    .word   0x0d12f357              /* vsetvli e32,m2 */
    .word   0x2e000057              /* vxor.vv v0,v0,v0 */
    li      t0, 32
    .word   0x0c02f357              /* vsetvli e8,m1 */
    beqz    a3, 2f
1:
    .word   0x02050107              /* vle8.v v2,(a0) */
    .word   0x02058207              /* vle8.v v4,(a1) */
    .word   0xe241302b              /* vmadot */
    addi    a0, a0, 32
    addi    a1, a1, 32
    addi    a3, a3, -1
    bnez    a3, 1b
2:
    li      t0, 16
    .word   0x0d12f357              /* vsetvli e32,m2 */
    .word   0x02066027              /* vse32.v v0,(a2) */
    ret
    .size ime_gemm_tile_x100, .-ime_gemm_tile_x100

    .align 3
    .globl ime_gemm_tile_a100
    .type ime_gemm_tile_a100, @function
ime_gemm_tile_a100:
    li      t0, 64
    .word   0x0d12f357              /* vsetvli e32,m2 */
    .word   0x2e000057              /* vxor.vv v0,v0,v0 */
    li      t0, 128
    .word   0x0c02f357              /* vsetvli e8,m1 */
    beqz    a3, 4f
3:
    .word   0x02050107              /* vle8.v v2,(a0) */
    .word   0x02058207              /* vle8.v v4,(a1) */
    .word   0xe241302b              /* vmadot */
    addi    a0, a0, 128
    addi    a1, a1, 128
    addi    a3, a3, -1
    bnez    a3, 3b
4:
    li      t0, 64
    .word   0x0d12f357              /* vsetvli e32,m2 */
    .word   0x02066027              /* vse32.v v0,(a2) */
    ret
    .size ime_gemm_tile_a100, .-ime_gemm_tile_a100

    .align 3
    .globl ime_vstart_zero
    .type ime_vstart_zero, @function
ime_vstart_zero:
    .word   0x00801073              /* csrw vstart, zero */
    ret
    .size ime_vstart_zero, .-ime_vstart_zero
