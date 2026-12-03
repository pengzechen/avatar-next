/*
   SPDX-License-Identifier: MIT

   kernel/task/riscv64/vec.S — RISC-V 向量（RVV）用户态寄存器保存/恢复

   内核工具链是 binutils 2.37（RVV 1.0 之前的版本），汇编器不认识
   vsetvli / vle8.v / vse8.v。这里用 .word 直接给编码（已用 clang 18 +
   rv64gcv 交叉验证，与 qemu-riscv64 的 v1.0 行为一致）：

     vsetvli t5, t0, e8, m1, ta, ma     = 0x0c02ff57  (AVL=vlenb, rd=t5)
     vse8.v  vN, 0(a0)                  = 0x02050027 | (N << 7)
     vle8.v  vN, 0(a0)                  = 0x02050007 | (N << 7)

   缓冲区布局（每任务一块，4096 + 64 字节）：
     [0 .. 32*vlenb)    v0..v31，每个寄存器 vlenb 字节
     [4096]             vlenb
     [4104]             vtype
     [4112]             vl
     [4120]             vstart
     [4128]             vcsr

   调用约定：
     - 调用前 sstatus.VS 必须是 Initial 或 Dirty（否则向量指令非法）。
     - a0 = 缓冲区基址。X100(vlenb=32) 和 A100(vlenb=128) 共用同一段代码：
       逐个寄存器按保存的 vlenb 前进。
   - vtype/vl 的恢复放在 vle8.v 之后（否则 vle8.v 会按错误的 vtype 解码）。
 */
.section .text
/*
   ⚠️ 这里全是手写 .word（汇编写不了 V 指令），链接器不知道它们是
   4 字节指令。默认 -march=rv64gc 会做 RVC 压缩 + 链接松弛，前面的
   lui/add 被压成 2 字节后，后面的 .word 就会落到 2 mod 4 的地址上。
   QEMU TCG 不检查取指对齐，能跑；K3 硬件会把它当成 16 位压缩指令，
   报 illegal instruction（stval 却是那个 32 位 word）。

   norvc + norelax 强制本文件所有标准指令 4 字节，stval 里的
   0x0c007057 / 0x02050007 才能永远落在 4 字节边界上。
*/
.option norvc
.option norelax
.align  3

.global riscv_vec_save_regs
riscv_vec_save_regs:
    csrr    t0, 0xc22               /* t0 = vlenb */
    csrr    t1, 0xc21               /* vtype */
    csrr    t2, 0xc20               /* vl */
    csrr    t3, 0x008               /* vstart */
    csrr    t4, 0x00f               /* vcsr */
    li      t6, 4096
    add     t6, a0, t6
    sd      t0, 0(t6)
    sd      t1, 8(t6)
    sd      t2, 16(t6)
    sd      t3, 24(t6)
    sd      t4, 32(t6)

    .word   0x0c02ff57              /* vsetvli t5, t0, e8, m1, ta, ma */

    /* 32 × { vse8.v vN, 0(a0); add a0, a0, t0 } */
.macro VSE8 n
    .word   (0x02050027 | ((\n) << 7))
    add     a0, a0, t0
.endm
    VSE8 0
    VSE8 1
    VSE8 2
    VSE8 3
    VSE8 4
    VSE8 5
    VSE8 6
    VSE8 7
    VSE8 8
    VSE8 9
    VSE8 10
    VSE8 11
    VSE8 12
    VSE8 13
    VSE8 14
    VSE8 15
    VSE8 16
    VSE8 17
    VSE8 18
    VSE8 19
    VSE8 20
    VSE8 21
    VSE8 22
    VSE8 23
    VSE8 24
    VSE8 25
    VSE8 26
    VSE8 27
    VSE8 28
    VSE8 29
    VSE8 30
    VSE8 31
    ret

.align  3
.global riscv_vec_load_regs
riscv_vec_load_regs:
    li      t6, 4096
    add     t6, a0, t6
    ld      t0, 0(t6)               /* 保存时的 vlenb（步长） */
    .word   0x0c02ff57              /* vsetvli t5, t0, e8, m1, ta, ma */

    /* 32 × { vle8.v vN, 0(a0); add a0, a0, t0 } */
.macro VLE8 n
    .word   (0x02050007 | ((\n) << 7))
    add     a0, a0, t0
.endm
    VLE8 0
    VLE8 1
    VLE8 2
    VLE8 3
    VLE8 4
    VLE8 5
    VLE8 6
    VLE8 7
    VLE8 8
    VLE8 9
    VLE8 10
    VLE8 11
    VLE8 12
    VLE8 13
    VLE8 14
    VLE8 15
    VLE8 16
    VLE8 17
    VLE8 18
    VLE8 19
    VLE8 20
    VLE8 21
    VLE8 22
    VLE8 23
    VLE8 24
    VLE8 25
    VLE8 26
    VLE8 27
    VLE8 28
    VLE8 29
    VLE8 30
    VLE8 31

    /*
       vtype(0xc21)/vl(0xc20) 是只读 CSR，不能 csrw；但**必须**恢复：
       抢占可以发生在两条向量指令之间，用户代码在同一个 vl/vtype 下
       继续执行。用 vsetvl（寄存器形式）一次性恢复 vtype=t1、vl=t2：

           vsetvl t5, t2, t1

       vsetvl 的 vtype 是合法的用户值，vl 也来自同一 VLEN/同一 vtype，
       因此不会置 vill。恢复完再写 vstart/vcsr。
    */
    ld      t1, 8(t6)
    ld      t2, 16(t6)
    .word   0x8063ff57              /* vsetvl t5, t2, t1 */
    ld      t3, 24(t6)
    csrw    0x008, t3
    ld      t4, 32(t6)
    csrw    0x00f, t4
    ret

/*
   riscv_vec_vlenb_probe — 安全读取 vlenb；本核没有 V 扩展时返回 0

   为什么需要它：原实现在 C 里用 "写 sstatus.VS 再读回" 判断 V 是否存在。
   规范说 V 未实现时 VS 是只读 0，但 QEMU 的 rv64imafdch（有 H、无 V）
   模型上 VS 是可写的，读回非 0 → 误判 V 存在 → 紧接着读 0xc22(vlenb)
   触发非法指令，SMP=4 的 ltp-full 就挂在 riscv_vec_probe+0x20。

   做法：a0 先置 0，把 csrr vlenb **单独放在一个有符号的地址上**。
   无 V 时该指令触发非法指令；boot/riscv64/exception.c 的同步异常处理
   只对 sepc == riscv_vec_vlenb_probe_insn 这一种情况放行（sepc += 4
   后返回），于是从 ret 继续、a0 仍是 0。没有 V 的核（SG2002/C906、
   不带 v=true 的 QEMU）因此走正常路径，而不是 panic。

   注意：本文件开头的 .option norvc 保证 csrr 是 4 字节指令，
   异常处理器里的 sepc += 4 才成立。
*/
.global riscv_vec_vlenb_probe
.global riscv_vec_vlenb_probe_insn
riscv_vec_vlenb_probe:
    li      a0, 0
riscv_vec_vlenb_probe_insn:
    csrr    a0, 0xc22
    ret
