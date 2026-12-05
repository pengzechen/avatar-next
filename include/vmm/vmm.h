/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   include/vmm.h — VMM 类型和公共 API

   架构模型：vCPU = task, VM = process(虚拟进程)
   当前实现仅支持 AArch64 + VHE(Virtualization Host Extensions)。

   vcpu_t 前部固定偏移(与 el2_vmcs.S / vcpu_ctx.S 必须完全一致)：

     Offset   0 : r[0..30]      = 31 × 8 = 248 B   (x0-x30 guest GPRs)
     Offset 248 : sp_el1        = 8 B               (guest SP_EL1)
     Offset 256 : elr           = 8 B               (guest PC = ELR_EL2)
     Offset 264 : spsr          = 8 B               (guest PSTATE = SPSR_EL2)
     Offset 272 : host_ctx[13]  = 13 × 8 = 104 B   (x19-x28, x29, x30, sp)
     Offset 376 : host_vbar     = 8 B               host VBAR_EL2
     Offset 384 : host_tpidr    = 8 B               host per-CPU pointer
     Offset 392 : sysregs[128]  = 128 B             (guest EL1 系统寄存器)
     Offset 568 : fp_pad        = 8 B               对齐填充
     Offset 576 : fpsimd[66]    = 528 B             guest q0-q31 + FPCR/FPSR

   以上偏移由下方 VCPU_* 宏固化, 请勿在 C 侧调整字段顺序。
*/
#ifndef KERNEL_VMM_H
#define KERNEL_VMM_H

#include "types.h"
#include "arch.h"
#include "spinlock.h"        /* vcpu_t.irq_lock：中断注入与 entry/exit 同步互斥 */
#include "task/completion.h" /* vcpu_t.start：AP 启动闸门 */
#include "vmm_mmio.h"
#include "vmm_virq.h" /* virq_t：设备中断线的架构无关命名 */

/*
   中断控制器的头只能出现在各自架构的守卫里 —— 共享头不该命名任何具体
   控制器。

   「中断抽象」已经落地, 但不是换成一个统一的 vmm_vintc.h：真正能统一的
   只有「一根设备中断线」那一层, 见 vmm_virq.h(那里写清了为什么不给控制器
   做 ops 表)。四个控制器后端原样保留。

   注意： vmm_vgic.h 从前是无条件包含的, 于是 GICv2 的定义被拖进包含本头的
   全部 TU(三个架构都算)。
*/
#if ARCH_AARCH64
#include "arch/aarch64/stage2.h" /* s2_ctx_t：vm_t 里每个 VM 一份 stage-2 */
#include "vmm/vmm_vgic.h"        /* vgic_t：GICv2 后端 */
#include "vmm/vmm_vpl011.h"      /* vpl011_init/destroy：状态已搬进 vpl011.c 的池 */
#endif
#if ARCH_AARCH64 && DRIVER_GIC_V3
#include "vmm_vgicv3.h"
#endif

#if ARCH_RISCV64
#include "arch/riscv64/gstage.h" /* gstage_ctx_t：vm_t 里每个 VM 一份 G-stage */
#include "vmm/vmm_vplic.h"       /* vplic_init/destroy：状态已搬进 vplic.c 的池 */
#endif
/*
   uart16550 是 riscv64 与 x86_64 共用的 guest 控制台型号(两个架构都编
   kernel/vmm/vdev/vuart16550.c), 所以状态字段两个架构都要有。
*/
#if ARCH_RISCV64 || ARCH_X86_64
#include "vmm/vmm_uart16550.h" /* uart16550_init/destroy：状态已搬进 vuart16550.c 的池 */
#endif

#if ARCH_X86_64
#include "arch/x86_64/ept.h"     /* ept_ctx_t：vm_t 里每个 VM 一份 EPT */
#include "vmm/vmm_vlapic.h"      /* vlapic_state_t：每个 VM 一份 vLAPIC */
#include "vmm/vmm_x86_chipset.h" /* x86_chipset_state_t：PIC/PIT/IOAPIC 桩 */
#endif

/* ── asm 可见的固定偏移(与 el2_vmcs.S 对齐)─────────────────── */
#define VCPU_R0         0   /* x0-x30, 31×8 bytes */
#define VCPU_SP_EL1     248 /* 31*8 */
#define VCPU_ELR        256 /* 31*8 + 8 */
#define VCPU_SPSR       264 /* 31*8 + 16 */
#define VCPU_HOSTCTX    272 /* 31*8 + 24 */
#define VCPU_HOST_VBAR  376 /* saved host VBAR_EL2 */
#define VCPU_HOST_TPIDR 384 /* saved host per-CPU pointer */
#define VCPU_SYSREGS    392 /* guest EL1 sysregs */
#define VCPU_EXIT_TYPE  520 /* VCPU_SYSREGS + VCPU_SYSREGS_SIZE */
#define VCPU_ESR        528
#define VCPU_FAR        536
#define VCPU_HPFAR      544
#define VCPU_CNTV_CTL   552
#define VCPU_CNTV_CVAL  560
/*
   568: 填充到 16 B 边界；576 起是 guest 的 FP/SIMD 现场。
   q0-q31 共 512 B, 随后是 FPCR/FPSR。

   注意： 这组寄存器没有 EL 银行：guest 用户态/内核, 宿主内核用的是同一组
   物理 q0-q31 和 FPCR/FPSR。宿主 C 代码允许生成 SIMD(见 Makefile),
   且 vCPU 任务之间会时间片轮转, 所以必须在每次 guest exit/entry 两端都
   保存/恢复 —— 否则 guest 的 NEON 状态会被宿主或另一颗 vCPU 静默破坏。
*/
#define VCPU_FPSIMD      576
#define VCPU_FPSIMD_SIZE 528 /* 32*16 + 8 + 8 */
#define VCPU_FPSIMD_FPCR 512 /* 相对 VCPU_FPSIMD 的偏移 */
#define VCPU_FPSIMD_FPSR 520

/* sysregs 缓冲区：保存 guest EL1 系统寄存器, 128 B 足够覆盖 Phase 2 用到的子集 */
#define VCPU_SYSREGS_SIZE 128

/* ── VMM 退出原因(对标 x86 VMX_RESUME/VMEXIT 等)──────────── */
#define EL2_RESUME  0 /* 继续运行 guest */
#define EL2_VMEXIT  1 /* guest 正常结束 */
#define EL2_VMABORT 2 /* guest 中止 */
#define EL2_VMSKIP  3 /* 跳过当前指令后继续 */
#define EL2_EXIT    4 /* 未处理陷入, 终止 VMM 循环 */

/* HVC hypercall number(与 guest_test.S 保持一致) */
#define HVC_DONE  0
#define HVC_PRINT 1

/* ── 最大 vCPU 数量 ──────────────────────────────────────────

   12 是 aarch64 guest 实测过的上限(宿主 SMP=4 GUEST_VCPUS=12)。
   vm_t 里的 vcpu[] 与 guest_stack[] 都按它静态开, 改大要同时看
   VGIC3_MAX_VCPUS / VLAPIC_MAX_VCPUS 的静态断言与 vmx.c 的
   MAX_VMS*MAX_VCPUS 池(BSS 线性增长)。
*/
#define MAX_VCPUS 12

/* vCPU 运行期状态(vcpu_task_create / vmm_run_vcpu / vcpu_task_fn 维护) */
#define VCPU_STATE_OFFLINE 0 /* 未运行(任务未创建, 或 AP 尚未被 CPU_ON) */
#define VCPU_STATE_RUNNING 1 /* 承载任务已创建, 已进入/即将进入 guest */
#define VCPU_STATE_STOPPED 2 /* 承载任务已退出 */

/* ── 同一个内核里最多几个 VM ──────────────────────────────────

   每个 VM 的 vm_t 里嵌着 vGIC(GICv3 时约 70 KB, 含 64 KB 的 dist_regs),
   vpl011 状态, 以及 stage-2 的静态 L1/L2 —— 合计约 80 KB。静态池 4 个 =
   约 320 KB BSS, 相对内核窗口(0x40080000 起, 到 rootfs 保留区还有 500 MB+)
   可以忽略；换成动态分配反而要几十页连续物理内存, 还会丢掉表所需的
   对齐保证。所以用静态池。

   注意： 必须 <= stage2.h 的 STAGE2_MAX_VMS(静态 stage-2 表按 slot 索引)。
*/
#define MAX_VMS 32

/* VM 生命周期状态(vm.c 的 vm_alloc/vm_free 维护) */
#define VM_FREE      0 /* 槽位可用 */
#define VM_LOADING   1 /* 正在加载镜像, 建 stage-2 */
#define VM_RUNNING   2 /* vCPU 任务在跑 */
#define VM_SUSPENDED 3 /* vCPU 任务被 park, 状态完整保留 */
#define VM_DYING     4 /* 最后一颗 vCPU 退出, 正在拆, 尚未归还槽位 */

/*
   哪些架构已经实现「从 rootfs 加载并启动 Linux guest」(kernel/vmm/loader/guest_loader.c)。
   用一个宏而不是到处写 #if ARCH_AARCH64：/dev/vmm, kernel_main 的直启分支
   都要按它开关, 散落的架构判断会在加架构时漏掉一处。

   CONFIG_VMM 由 Makefile 的 VMM=0/1 转成 -DCONFIG_VMM（mk/variants.mk）。
   VMM=0 时 kernel/vmm/ 整段不编, 所以这里必须同时为 0 —— 否则
   fs/pseudofs/pseudofs.c 仍会注册 /dev/vmm, 链接期直接 undefined reference
   到 vmm_dev_*。头文件被单独包含时（比如文档工具）默认按 1 处理。
*/
#ifndef CONFIG_VMM
#define CONFIG_VMM 1
#endif

#define VMM_GUEST_LINUX_SUPPORTED (CONFIG_VMM && (ARCH_AARCH64 || ARCH_RISCV64 || ARCH_X86_64))

/* 前向声明：避免与 task.h 循环包含 */
struct task;

/* ── vCPU 控制块 ─────────────────────────────────────────────

   架构特定：AArch64 与 x86_64 使用不同的字段布局。
   vmm_run_vcpu 只访问公共字段 vcpu_id / launched / vm。
   ───────────────────────────────────────────────────────────
*/
#if ARCH_AARCH64
/* 前 VCPU_SYSREGS + VCPU_SYSREGS_SIZE 字节由汇编直接寻址, 勿调整顺序 */
typedef struct vcpu {
    /* ── asm-accessible(勿改动顺序)────────────────────── */
    uint64_t r[31];                     /* x0-x30 guest GPRs    offset=0 */
    uint64_t sp_el1;                    /* guest SP_EL1         offset=248 */
    uint64_t elr;                       /* guest PC             offset=256 */
    uint64_t spsr;                      /* guest PSTATE         offset=264 */
    uint64_t host_ctx[13];              /* host callee-saved+sp offset=272 */
    uint64_t host_vbar;                 /* host VBAR_EL2        offset=376 */
    uint64_t host_tpidr;                /* host per-CPU pointer offset=384 */
    uint8_t sysregs[VCPU_SYSREGS_SIZE]; /* guest EL1 sysregs offset=392 */
    uint64_t exit_type;                 /* 0=sync, 1=IRQ, 2=FIQ, 3=SError */
    uint64_t esr;                       /* ESR_EL2 captured on guest exit */
    uint64_t far;                       /* FAR_EL2 captured on guest exit */
    uint64_t hpfar;                     /* HPFAR_EL2 captured on guest exit */
    uint64_t cntv_ctl;                  /* guest virtual timer control */
    uint64_t cntv_cval;                 /* guest virtual timer compare */
    uint64_t fp_pad;                    /* 对齐填充, 勿删(offset=568) */
    uint64_t fpsimd[66] __attribute__((aligned(16)));
    /* q0-q31 + FPCR + FPSR offset=576 */

    /* ── C-only 字段 ──────────────────────────────────── */
    int vcpu_id;              /* vCPU 编号 */
    int launched;             /* 已进入 guest 至少一次？ */
    uint64_t page_table_base; /* VTTBR_EL2 (VMID:PGD) */
    struct vm *vm;            /* 所属 VM 反向指针 */

    /* ── 多 vCPU 运行期视角(三架构同名, 与架构无关)────────── */
    int host_cpu;      /* 最近一次进/出 guest 的宿主 CPU；-1 = 未运行 */
    int state;         /* VCPU_STATE_OFFLINE / RUNNING / STOPPED */
    struct task *task; /* 承载本 vCPU 的内核任务 */

    /*
       中断注入的次序域(per-vCPU)。

       所有来自 VMM 侧的注入都走 vmm_vcpu_inject_irq(), 它持这把锁把
       pending 写进本 vCPU 的控制器视图；而本 vCPU 的 entry/exit 同步
       (vmm_arch_restore_guest_ctx / save_guest_ctx)也持同一把锁。于是：
         - 注入与同步不会各写一半(set_pending 不会被 LR 扫描踩掉)；
         - 两次注入之间有一个全序(锁的 acquire/release)；
         - 解锁后再 kick, 保证目标先看到 pending, 再被要求退出 guest。
       它不决定硬件的投递优先级(GIC INTID / LAPIC vector 各有优先级),
       只保证状态完整, 可观测。
    */
    spinlock_noirq_t irq_lock;

    /*
       AP 启动闸门。

       非 BSP 的 vCPU 任务创建后先 completion_wait(&start) 睡下, 等 guest
       通过 PSCI CPU_ON 把入口状态填好再放行。不能用「查标志 + task_block
       裸写」：那有 lost-wakeup 窗口(见 include/task/completion.h)。

       放在结构体末尾：前面 asm 直接寻址的固定偏移不受影响。
    */
    completion_t start;
} vcpu_t;

/*
   el2_vmcs.S 用字面量偏移寻址 fpsimd；布局被 C 侧无意改掉时必须编译期失败,
   否则运行期表现是 guest NEON 状态随机损坏(或 stp q 未对齐直接 abort)。
*/
_Static_assert(offsetof(vcpu_t, fpsimd) == VCPU_FPSIMD, "el2_vmcs.S fpsimd @576");
_Static_assert((offsetof(vcpu_t, fpsimd) & 15) == 0, "fpsimd must stay 16-byte aligned for stp q");
_Static_assert(sizeof(((vcpu_t *)0)->fpsimd) == VCPU_FPSIMD_SIZE, "fpsimd array must cover q0-q31 + FPCR + FPSR");

#elif ARCH_X86_64
/*
   x86_64 guest GPR 保存区(与 vmx_run.S VCPU_X86_* 偏移一致)
     rax +0x00  rbx +0x08  rcx +0x10  rdx +0x18
     rbp +0x20  rsi +0x28  rdi +0x30
     r8  +0x38  r9  +0x40  r10 +0x48  r11 +0x50
     r12 +0x58  r13 +0x60  r14 +0x68  r15 +0x70
     rflags +0x78
*/
typedef struct {
    uint64_t rax;    /* +0x00 */
    uint64_t rbx;    /* +0x08 */
    uint64_t rcx;    /* +0x10 */
    uint64_t rdx;    /* +0x18 */
    uint64_t rbp;    /* +0x20 */
    uint64_t rsi;    /* +0x28 */
    uint64_t rdi;    /* +0x30 */
    uint64_t r8;     /* +0x38 */
    uint64_t r9;     /* +0x40 */
    uint64_t r10;    /* +0x48 */
    uint64_t r11;    /* +0x50 */
    uint64_t r12;    /* +0x58 */
    uint64_t r13;    /* +0x60 */
    uint64_t r14;    /* +0x68 */
    uint64_t r15;    /* +0x70 */
    uint64_t rflags; /* +0x78 (from VMCS GUEST_RFLAGS on exit) */
} x86_guest_regs_t;

/* vmx_run.S 中使用的 vcpu->regs 字段偏移(vcpu_t 起始处) */
#define VCPU_X86_RAX 0x00
#define VCPU_X86_RBX 0x08
#define VCPU_X86_RCX 0x10
#define VCPU_X86_RDX 0x18
#define VCPU_X86_RBP 0x20
#define VCPU_X86_RSI 0x28
#define VCPU_X86_RDI 0x30
#define VCPU_X86_R8  0x38
#define VCPU_X86_R9  0x40
#define VCPU_X86_R10 0x48
#define VCPU_X86_R11 0x50
#define VCPU_X86_R12 0x58
#define VCPU_X86_R13 0x60
#define VCPU_X86_R14 0x68
#define VCPU_X86_R15 0x70

typedef struct vcpu {
    x86_guest_regs_t regs; /* guest GPRs, offset=0, 与 vmx_run.S 对齐 */
    /* ── C-only 字段(launched 的位置被 vmx_run.S 硬编码为 0x84)── */
    int vcpu_id;
    int launched;
    uint64_t page_table_base; /* guest CR3 的 GPA(EPT 下的物理地址) */
    struct vm *vm;
    /*
       vmx_run.S 在 VMLAUNCH/VMRESUME 前用 vmptrld 重新装载这块 VMCS。
       放在 vm 之后、offset 0x98：asm 硬编码该偏移，前面字段不动。
    */
    uint64_t vmcs_pa;

    /*
       ── 本次 VM-exit 的现场快照(在 vmm_arch_enter_guest 里、宿主
          IRQ 仍关闭且 current VMCS 确定是自己时抓) ─────────────
        exit_handler 后续可能被抢占；不要再依赖 vmcs_read()。
    */
    uint64_t exit_reason;
    uint64_t exit_rip;
    uint64_t exit_inst_len;
    uint64_t exit_qual;
    uint64_t exit_guest_phys;
    uint64_t exit_intr_info;
    uint64_t exit_rsp;
    uint64_t exit_valid;

    /*
       ── x86 虚拟 MSR 影子 ─────────────────────────────────────

       MSR bitmap 把所有 MSR 访问都陷入 VMM(vmx.c 的 msr_bitmap_init),
       因此 guest 的 wrmsr 不会碰到真实硬件 —— 否则 Linux 一开机写
       STAR/LSTAR/EFER/FS_BASE 就把宿主自己的 syscall 环境搞坏了。
       这里只放 Linux 真正会用到的那几个；其余 MSR 访问按「未知」处理
       (读回 0, 写忽略), 需要时再往这里加。
    */
    uint64_t msr_efer;
    uint64_t msr_star, msr_lstar, msr_cstar, msr_sfmask;
    uint64_t msr_fs_base, msr_gs_base, msr_kernel_gs_base;
    uint64_t msr_pat;
    uint64_t apic_base; /* IA32_APIC_BASE：vLAPIC 的使能/模式位 */

    /*
       ── 待注入 guest 的事件 ───────────────────────────────────

       VS→HS 抢断后, 被 VMM 拦下的中断/异常要经 VM-entry
       interruption-information 送回 guest。guest 当时屏蔽着中断就置
       intr_window, 让硬件在它开中断的那一刻(exit 7)再回来投递。
    */
    uint64_t pending_event; /* 0 = 无；否则是 0x4016 的完整编码 */
    uint64_t pending_errcode;
    int intr_window;

    /*
       ── guest 启动状态(由 guest_loader 填, vmcs_init_guest 使用)──

       x86 的 guest 状态大部分在 VMCS 字段里(RIP/RSP/CR3/段), 不在
       vcpu_t 里。为了不改 vmx.c 里那套"玩具 guest 用 entry 指针"的老路径,
       这里放一组可选的启动值：置了就用它, 没置就退回旧行为。
    */
    uint64_t g_rip; /* 0 = 用 vmcs_init_guest 的 entry 参数 */
    uint64_t g_rsp;
    uint64_t g_cr3;      /* GPA(EPT 负责翻译) */
    uint64_t g_gdt_base; /* GPA */
    uint32_t g_gdt_limit;
    int g_boot_linux; /* 1 = Linux 引导路径 */

    /*
       AP 的入口形态(INIT/SIPI 之后)：1 = 16 位实模式起点。

       BSP 走 Linux 引导协议(32 位保护模式), AP 由 guest 的 ICR 写 SIPI
       启动 —— 两者 VMCS 的段/CR/EFER 布局完全不同, 所以不能只看
       g_boot_linux。置位时 g_rip 存的是 SIPI 的 CS 基址(vector << 12),
       GUEST_RIP 恒为 0(实模式 EIP)。见 vmcs_init_guest 的实模式分支。
    */
    int g_ap_reset;

    /*
       VMCS 是否已在跑 vCPU 的这颗核上初始化过(每个 VM 生命周期一次)。

       不能沿用 vmx_vcpu_setup() 在 /bin/vmm-run 所在核上的初始化：
         1) VMCLEAR 只对本核 current 的 VMCS 有效 —— setup 核 clear 之后
            vCPU 核一 VMPTRLD, 那块 VMCS 就"搬"走了, 下次再在 setup 核上
            clear 是空操作, launch state 永远停在 launched ⇒ 第二次启动的
            VMLAUNCH 报 inst_error=0x4(VMLAUNCH with non-clear VMCS)。
         2) VMCLEAR 会把 VMCS 复位成"上次退出时的快照", 所以它必须发生在
            写字段之前 —— 先 clear 再 setup 的顺序不能反。
       两条合起来只有一个写法：clear + 全部初始化一起, 在 vCPU 核上做完。
       字段放末尾 —— vmx_run.S 硬编码了 launched@0x84 等偏移, 不能动前面。
    */
    int vmcs_ready;

    /* ── 多 vCPU 运行期视角(三架构同名, 与架构无关)────────── */
    int host_cpu;      /* 最近一次进/出 guest 的宿主 CPU；-1 = 未运行 */
    int state;         /* VCPU_STATE_OFFLINE / RUNNING / STOPPED */
    struct task *task; /* 承载本 vCPU 的内核任务 */

    /*
       中断注入的次序域(per-vCPU)。

       所有来自 VMM 侧的注入都走 vmm_vcpu_inject_irq(), 它持这把锁把
       pending 写进本 vCPU 的控制器视图；而本 vCPU 的 entry/exit 同步
       (vmm_arch_restore_guest_ctx / save_guest_ctx)也持同一把锁。于是：
         - 注入与同步不会各写一半(set_pending 不会被 LR 扫描踩掉)；
         - 两次注入之间有一个全序(锁的 acquire/release)；
         - 解锁后再 kick, 保证目标先看到 pending, 再被要求退出 guest。
       它不决定硬件的投递优先级(GIC INTID / LAPIC vector 各有优先级),
       只保证状态完整, 可观测。
    */
    spinlock_noirq_t irq_lock;

    /*
       AP 启动闸门。

       非 BSP 的 vCPU 任务创建后先 completion_wait(&start) 睡下, 等 guest
       通过 PSCI CPU_ON 把入口状态填好再放行。不能用「查标志 + task_block
       裸写」：那有 lost-wakeup 窗口(见 include/task/completion.h)。

       放在结构体末尾：前面 asm 直接寻址的固定偏移不受影响。
    */
    completion_t start;
} vcpu_t;
_Static_assert(offsetof(vcpu_t, vmcs_pa) == 0x98, "vmx_run.S vmcs_pa @0x98");

/*
   编译期钉死结构体偏移 == vmx_run.S 里硬编码的偏移。
   vmx_run.S 用 0x78(regs.rflags) / 0x84(launched) 直接寻址, 改字段顺序
   会让 guest 寄存器保存到错误的槽位 —— 而症状是「guest 随机跑飞」。
*/
_Static_assert(offsetof(vcpu_t, regs) == VCPU_X86_RAX, "vmx_run.S regs @0x00");
_Static_assert(offsetof(vcpu_t, regs.rflags) == 0x78, "vmx_run.S rflags @0x78");
_Static_assert(offsetof(vcpu_t, vcpu_id) == 0x80, "vmx_run.S vcpu_id @0x80");
_Static_assert(offsetof(vcpu_t, launched) == 0x84, "vmx_run.S launched @0x84");

#elif ARCH_RISCV64
/*
   RISC-V H-extension 软件 VMCS

   vcpu_t 前部固定偏移(与 hext_vcpu.S VCPU_RV_* 宏完全一致)：

     Offset   0 : r[0..31]      = 32 × 8 = 256 B   (x0-x31 guest GPRs)
     Offset 256 : vsepc          = 8 B               (guest 自己的 sepc)
     Offset 264 : vsstatus       = 8 B               (guest sstatus)
     Offset 272 : vstvec         = 8 B               (guest trap vector)
     Offset 280 : vsscratch      = 8 B               (guest sscratch)
     Offset 288 : vsatp          = 8 B               (guest page table)
     Offset 296 : vsie           = 8 B               (guest int enable)
     Offset 304 : scause_save    = 8 B               (陷入原因, HS侧保存)
     Offset 312 : stval_save     = 8 B               (陷入附加值)
     Offset 320 : htval_save     = 8 B               (Stage-2 guest PA)
     Offset 328 : hstatus_save   = 8 B               (陷阱时的 hstatus)
     Offset 336 : pc             = 8 B               (恢复 PC, 来自 HS sepc)
     Offset 344 : host_ctx[16]   = 16 × 8 = 128 B   (ra,s0-s11,sp,orig_stvec,tp)
     Offset 472 : htinst_save    = 8 B               (htinst, MMIO 取指回退)

   host_ctx 布局(与 hext_vcpu.S 对齐)：
     [0]  ra   [1]  s0   [2]  s1   [3]  s2   [4]  s3
     [5]  s4   [6]  s5   [7]  s6   [8]  s7   [9]  s8
     [10] s9   [11] s10  [12] s11  [13] sp   [14] orig_stvec
     [15] tp

   注意： host_ctx 必须覆盖 ra/s0-s11/sp/gp/tp 全部「跨调用保持」的寄存器。
   gp 由陷阱向量用 `la gp, __global_pointer$` 重建(不占槽位), **tp 必须
   显式存取 —— 宿主内核把 tp 当 per-CPU 指针用, 而进入 guest 时它会被
   换成 guest 的 x4。漏了这个槽位, 宿主回来之后每一次取 CPU id / per-CPU
   变量都会踩到 guest 的地址上(实测表现为 klog_cpu_id 取址缺页 + 之后
   陷在异常处理里的死循环)。历史上这里只有 15 个槽位, 只恢复了 gp,
   tp 是后补的第 16 个 —— 加寄存器时请连带检查这一条。
*/

/* ── asm 可见的固定偏移 ──────────────────────────────────────── */
#define VCPU_RV_R0           0   /* x0-x31, 32×8 bytes */
#define VCPU_RV_VSEPC        256 /* 32*8 */
#define VCPU_RV_VSSTATUS     264
#define VCPU_RV_VSTVEC       272
#define VCPU_RV_VSSCRATCH    280
#define VCPU_RV_VSATP        288
#define VCPU_RV_VSIE         296
#define VCPU_RV_SCAUSE       304
#define VCPU_RV_STVAL        312
#define VCPU_RV_HTVAL        320
#define VCPU_RV_HSTATUS      328            /* 陷阱时的 hstatus(含 SPVP) */
#define VCPU_RV_PC           336            /* 恢复 PC(HS sepc) */
#define VCPU_RV_HOSTCTX      344            /* host_ctx[16] = 128 B */
#define VCPU_RV_HOSTSTVEC    (344 + 14 * 8) /* = 456: 原主 stvec (host_ctx[14]) */
#define VCPU_RV_HTINST       (344 + 16 * 8) /* = 472: htinst(在 host_ctx 之后) */

/*
   远端 fence 请求位(vcpu->remote_fence)。只区分「要不要执行哪条失效
   指令」；地址/ASID/VMA 一律忽略(全刷), 语义上永远安全。
*/
#define RV_REMOTE_FENCE_I    (1u << 0)      /* remote fence.i    → fence.i */
#define RV_REMOTE_SFENCE_VMA (1u << 1)      /* remote sfence.vma → hfence.vvma(all) */

typedef struct vcpu {
    /* ── asm-accessible(勿改动顺序)────────────────────── */
    uint64_t r[32];        /* x0-x31 guest GPRs    offset=0 */
    uint64_t vsepc;        /* guest 自己的 sepc    offset=256 */
    uint64_t vsstatus;     /* guest sstatus        offset=264 */
    uint64_t vstvec;       /* guest trap vector    offset=272 */
    uint64_t vsscratch;    /* guest sscratch       offset=280 */
    uint64_t vsatp;        /* guest page table     offset=288 */
    uint64_t vsie;         /* guest int enable     offset=296 */
    uint64_t scause_save;  /* 陷入原因              offset=304 */
    uint64_t stval_save;   /* 陷入附加值            offset=312 */
    uint64_t htval_save;   /* Stage-2 guest PA     offset=320 */
    uint64_t hstatus_save; /* 陷阱时的 hstatus     offset=328 */
    uint64_t pc;           /* 恢复 PC(HS sepc)   offset=336 */
    uint64_t host_ctx[16]; /* ra,s0-s11,sp,orig_stvec,tp    offset=344
                               [0]=ra [1-12]=s0-s11 [13]=sp [14]=orig_stvec
                               [15]=tp(per-CPU 指针, 见上方 host_ctx 说明)
                           */

    /* 注意： htinst ≠ htval：htval 是出错 GPA>>2, htinst 才是触发陷阱的指令。
       MMIO 模拟在「从 guest PC 取指失败」时用 htinst 回退, 用错寄存器会把
       一个地址当指令解码 —— 解出的长度/寄存器全是垃圾。偏移放在 host_ctx
       之后, 纯粹是为了不动 HCTX_* 那一组宏。
    */
    uint64_t htinst_save; /* htinst               offset=472 */

    /* ── C-only 字段 ──────────────────────────────────── */
    int vcpu_id;
    int launched;
    struct vm *vm;
    uint64_t timer_deadline; /* guest SBI 定时器截止(guest time 单位), 0=未设置 */

    /*
       SBI IPI 的软件挂起位：远端 vCPU 调 send_ipi 置 1, 本 vCPU 每次进
       guest 前据此置 hvip.VSSIP。guest 清 sip.SSIP 会连带清掉 hvip.VSSIP,
       所以每次 exit 要回读 hvip 把这一位同步掉(见 hext_run.c)。
    */
    uint64_t ipi_pending;

    /*
       IPI 的「注入记号」, 用来区分「guest 消费掉了这次 IPI」与「guest 运行
       期间又来了一个新的 IPI」。

       hvip.VSSIP 是 HS 写的, guest 清 sip.SSIP 会把它一起清掉。exit 时若
       只看「VSSIP 已清」就把软件 pending 清掉, 会误伤在 guest 运行期间由
       别的 vCPU 新发来的 IPI(那时 VSSIP 本来就是 0 —— 远端的写碰不到本
       hart 的 hvip)。KVM 用 irqs_pending_mask 解决同一问题; 这里用一个
       序号代替: 入口记下 ipi_seq, exit 时只有序号没变且 VSSIP 已被清,
       才认为那次注入被消费了。
    */
    uint64_t ipi_seq;          /* 每次 send_ipi 自增(写侧持 irq_lock) */
    uint64_t ipi_seq_at_entry; /* 入口注入时的快照 */
    int ipi_injected;          /* 本次 guest 运行开始时是否置了 VSSIP */

    /*
       远端 fence 请求(RV_REMOTE_*)。SBI RFENCE 的目标 hart 必须自己执行
       fence.i / sfence.vma；这里只记请求, 由目标 vCPU 下一次进 guest 前
       补执行(见 hext_run.c 的 vmm_arch_restore_guest_ctx)。
    */
    uint32_t remote_fence;

    /*
       ── VS-mode WFI 的宿主阻塞 ────────────────────────────────
       guest 在 VS-mode 执行 WFI 时, VMM 不能真的让 hart 睡在一个与
       guest 中断无关的宿主 wfi 上, 也不能 yield 一次就立刻回 guest 空转。
       这里用 completion 把 vCPU 任务真正挂起:
         - SBI IPI / 设备注入 / stop 请求 → vmm_vcpu_kick() 唤醒；
         - 宿主 tick(10ms) → vmm_riscv_host_tick() 唤醒，重查 guest
           定时器截止时间。
       被唤醒后 vmm_arch_exit_handler 返回 EL2_RESUME, 重新进 guest。
    */
    volatile int in_wfi;
    completion_t wfi_wake;

    /* ── 多 vCPU 运行期视角(三架构同名, 与架构无关)────────── */
    int host_cpu;      /* 最近一次进/出 guest 的宿主 CPU；-1 = 未运行 */
    int state;         /* VCPU_STATE_OFFLINE / RUNNING / STOPPED */
    struct task *task; /* 承载本 vCPU 的内核任务 */

    /*
       中断注入的次序域(per-vCPU)。

       所有来自 VMM 侧的注入都走 vmm_vcpu_inject_irq(), 它持这把锁把
       pending 写进本 vCPU 的控制器视图；而本 vCPU 的 entry/exit 同步
       (vmm_arch_restore_guest_ctx / save_guest_ctx)也持同一把锁。于是：
         - 注入与同步不会各写一半(set_pending 不会被 LR 扫描踩掉)；
         - 两次注入之间有一个全序(锁的 acquire/release)；
         - 解锁后再 kick, 保证目标先看到 pending, 再被要求退出 guest。
       它不决定硬件的投递优先级(GIC INTID / LAPIC vector 各有优先级),
       只保证状态完整, 可观测。
    */
    spinlock_noirq_t irq_lock;

    /*
       AP 启动闸门。

       非 BSP 的 vCPU 任务创建后先 completion_wait(&start) 睡下, 等 guest
       通过 PSCI CPU_ON 把入口状态填好再放行。不能用「查标志 + task_block
       裸写」：那有 lost-wakeup 窗口(见 include/task/completion.h)。

       放在结构体末尾：前面 asm 直接寻址的固定偏移不受影响。
    */
    completion_t start;
} vcpu_t;

/*
   编译期钉死结构体偏移 == hext_vcpu.S 里的 VCPU_RV_* / HCTX_* 宏。
   两边只靠注释约定, 加一个字段就会整体错位, 而错位的表现是"guest 随机
   跑飞"这种极难反查的故障(历史上 tp 槽位就是漏加过一次, 见上方说明)。
   与 include/arch/aarch64/exception.h 钉 trap_frame_t 是同一手法。
*/
_Static_assert(offsetof(vcpu_t, r) == VCPU_RV_R0, "hext_vcpu.S VCPU_R0");
_Static_assert(offsetof(vcpu_t, vsepc) == VCPU_RV_VSEPC, "hext_vcpu.S VCPU_VSEPC");
_Static_assert(offsetof(vcpu_t, vsstatus) == VCPU_RV_VSSTATUS, "hext_vcpu.S VCPU_VSSTATUS");
_Static_assert(offsetof(vcpu_t, vstvec) == VCPU_RV_VSTVEC, "hext_vcpu.S VCPU_VSTVEC");
_Static_assert(offsetof(vcpu_t, vsscratch) == VCPU_RV_VSSCRATCH, "hext_vcpu.S VCPU_VSSCRATCH");
_Static_assert(offsetof(vcpu_t, vsatp) == VCPU_RV_VSATP, "hext_vcpu.S VCPU_VSATP");
_Static_assert(offsetof(vcpu_t, vsie) == VCPU_RV_VSIE, "hext_vcpu.S VCPU_VSIE");
_Static_assert(offsetof(vcpu_t, scause_save) == VCPU_RV_SCAUSE, "hext_vcpu.S VCPU_SCAUSE");
_Static_assert(offsetof(vcpu_t, stval_save) == VCPU_RV_STVAL, "hext_vcpu.S VCPU_STVAL");
_Static_assert(offsetof(vcpu_t, htval_save) == VCPU_RV_HTVAL, "hext_vcpu.S VCPU_HTVAL");
_Static_assert(offsetof(vcpu_t, hstatus_save) == VCPU_RV_HSTATUS, "hext_vcpu.S VCPU_HSTATUS");
_Static_assert(offsetof(vcpu_t, pc) == VCPU_RV_PC, "hext_vcpu.S VCPU_PC");
_Static_assert(offsetof(vcpu_t, host_ctx) == VCPU_RV_HOSTCTX, "hext_vcpu.S HCTX_RA");
/* host_ctx[15] 必须正好是 tp 槽 —— 漏掉它宿主的 per-CPU 指针就被 guest 覆盖 */
_Static_assert(offsetof(vcpu_t, host_ctx) + 15 * 8 == VCPU_RV_HOSTCTX + 15 * 8, "hext_vcpu.S HCTX_TP");
_Static_assert(offsetof(vcpu_t, htinst_save) == VCPU_RV_HTINST, "hext_vcpu.S VCPU_HTINST");
#endif                                      /* ARCH_* */

/* ── VM 配置 ─────────────────────────────────────────────────── */
typedef struct vm_cfg {
    uint64_t mem_base; /* guest 物理内存基址(Stage-2 IPA base) */
    uint64_t mem_size; /* guest 物理内存大小 */
    int nr_vcpus;      /* vCPU 数量 */
} vm_cfg_t;

/* ── MMIO 总线(vmm_mmio.h)──────────────────────────────────── */
struct mmio_bus;

/* ── VM 控制块 ───────────────────────────────────────────────── */
typedef struct vm {
    vm_cfg_t cfg;
    vcpu_t vcpus[MAX_VCPUS]; /* 静态嵌入, 不动态分配 */
    int nr_vcpus;

    /*
       仍存活的 vCPU 任务数。VM 的销毁由最后一个退出的 vCPU 负责 ——
       单 vCPU 时等价于「退出即销毁」, 多 vCPU 时第一个退出不能拆掉还有
       兄弟在跑的 VM。计数在 vm.c 的池锁下维护。
    */
    int nr_vcpu_alive;

    /* ── VM 身份与生命周期(vm.c 的静态池管理)───────────────── */
    uint32_t vmid;         /* 1..255, 同时写进 VTTBR_EL2 的 VMID 域 */
    int slot;              /* 静态池下标(也用于索引 stage-2 静态表) */
    int state;             /* VM_FREE / VM_LOADING / ... */
    volatile int stop_req; /* 置位后 vCPU 任务在主循环顶部退出 */

#if ARCH_AARCH64
    /*
       每个 VM 自己的 Stage-2：页表, VMID, RAM 窗口, 按需页账本。

       从前这些是全局的(stage2.c 里的 s2_l1/s2_l2/s_vttbr…), 只能有一个 VM；
       而且 guest RAM 要预先分配 192 MiB 并整片清零。现在改成按需分页：
       表初始化后是空的, guest 首次访问某页时才分配宿主物理页并装映射
       (缺页处理见 kernel/vmm/aarch64/el2_run.c 的 handle_dabt)。
    */
    s2_ctx_t s2;

    /*
       控制台设备状态(vpl011_state_t)与它的锁不在这里 ——
       它们已按 vm->slot 搬进 kernel/vmm/vdev/vpl011.c 的静态池。
       见该文件顶部 vpl011_slot_t 的说明。
    */
#endif

    /*
       控制台归属：1 = 本 VM 的输出进自己的 TX 环(等 helper 来取)；
       0 = 直打宿主控制台(直启模式, 或后台 VM 的输出走 klog)。

       注意： 这个标志从前叫设备 state 里的 tx_channel(aarch64 是 vpl011 的,
       riscv/x86 是 uart16550 的), 是宿主侧的运行模式选择, 不是设备
       寄存器状态。放在设备 state 里的时候, *_init() 那句 memset 必须特意
       把它存下来再恢复(GUEST_CONSOLE.md §2 记着这个陷阱)。挪到 vm_t 之后
       memset 可以整片清零, 陷阱自然消失。

       设备侧通过 dev->priv → state->owner 回指到这里读取。
    */
    int console_owned;

    /*
       控制台设备状态(uart16550_state_t, riscv/x86 共用), 它的锁, 以及设备
       对象不在这里 —— 它们已按 vm->slot 搬进
       kernel/vmm/vdev/console/vuart16550.c 的静态池(aarch64 侧对应 vpl011.c)。
    */

#if ARCH_X86_64
    /*
       每 VM 自己的 EPT：页表, RAM 窗口, 按需页账本。
       与 aarch64 的 s2 / riscv 的 gstage 同义(三个架构各有一份 stage-2)。
    */
    ept_ctx_t ept;

    /*
       vLAPIC 的状态不在这里 —— 它已按 (vm->slot, vcpu_id) 搬进
       kernel/vmm/vdev/vlapic.c 的二维静态池。见该文件顶部 vlapic_slot_t。
    */

    /*
       传统芯片组桩(PIC / IO-APIC / PIT / 端口 0x61)。

       注意： 这些从前是 vmx.c 的文件级 static, 整机一份 —— 第二个 VM 启动时
       vmm_arch_vm_init() 里那段"复位设备桩"会把第一个 VM 的状态一起清掉。
    */
    x86_chipset_state_t chipset;
#endif

#if ARCH_RISCV64
    /*
       每 VM 自己的 G-stage：页表, VMID, RAM 窗口, 按需页账本。
       与 aarch64 的 s2 字段同义(那边是 stage-2 / VTTBR_EL2, 这边是
       G-stage / hgatp)。
    */
    gstage_ctx_t gstage;

    /*
       vPLIC 的状态, 锁与设备对象不在这里 —— 它们已按 vm->slot 搬进
       kernel/vmm/vdev/vplic.c 的静态池。见该文件顶部 vplic_slot_t。
    */

    /*
       hext_vcpu_setup() 给 guest 用的栈。

       从前是 `g_guest_stack[MAX_VCPUS][4096]` —— 按 vcpu_id 索引, 于是两个
       VM 的 vcpu0 会共用同一块栈。这个函数目前没有调用者(guest_loader 路径
       自己设 vcpu 状态), 但按 VM 分开才是它对多 VM 唯一安全的形态。
    */
#define VMM_GUEST_STACK_SIZE 4096
    uint8_t guest_stack[MAX_VCPUS][VMM_GUEST_STACK_SIZE];
#endif

    /*
       MMIO 总线 —— 三个架构都有(设备型号不同, 总线本身是同一样东西)。
       放守卫块外面：它们不是架构私有状态。
    */
    mmio_bus_t mmio_bus_storage;
    mmio_bus_t *mmio_bus;

#if ARCH_AARCH64
    /*
       AArch64 的虚拟中断控制器 + 两个 MMIO 设备对象(dev->priv 指向上面的状态)。

       注意： 这一块从前没有守卫, 于是 x86/riscv 的 vm_t 里白扛一份 vgic_t
      (含 dist_regs[4096], 6 KB 量级)和三个 mmio_device_t。它们只在
       kernel/vmm/aarch64/ 下被引用, 收进守卫是纯收益。

       vgic(GICv2)与 vgic3(GICv3)只会用到一个, 由 GIC=v2|v3 编译期二选一,
       但两个字段都保留：kernel/vmm/aarch64/vm_init.c 里用 DRIVER_GIC_V3 分支。
       GICv3 的结构体只在 GIC=v3 时才嵌入, 避免 v2 路径白扛 ~68KB。
    */
    vgic_t vgic;
    mmio_device_t vgicd_dev;
    mmio_device_t vgicc_dev;
#if DRIVER_GIC_V3
    vgic3_t vgic3;
    mmio_device_t vgic3d_dev;
    mmio_device_t vgic3r_dev;
#endif

    /*
       NPU 寄存器透传设备(RK3588)。平台没有 NPU 时不注册, ops 保持 NULL。
       见 include/vmm/vmm_vnpu.h。
    */
    mmio_device_t vnpu_dev;
#endif /* ARCH_AARCH64 */
} vm_t;

/*
   池大小必须 <= 各架构静态表的槽位数 —— 那些表按 vm->slot 索引,
   越界就是踩到隔壁(或 BSS 之外)。放到这里而不是各架构文件里：
   两边都要看得见 MAX_VMS 才能断言。
*/
#if ARCH_AARCH64
_Static_assert(MAX_VMS <= STAGE2_MAX_VMS, "MAX_VMS > STAGE2_MAX_VMS");
#endif
#if ARCH_RISCV64
_Static_assert(MAX_VMS <= GSTAGE_MAX_VMS, "MAX_VMS > GSTAGE_MAX_VMS");
#endif
#if ARCH_X86_64
_Static_assert(MAX_VMS <= EPT_MAX_VMS, "MAX_VMS > EPT_MAX_VMS");
/* vlapic.c 的池按 MAX_VCPUS 定长, 两边必须一致 */
_Static_assert(MAX_VCPUS <= VLAPIC_MAX_VCPUS, "MAX_VCPUS > VLAPIC_MAX_VCPUS");
#endif

/* ── vCPU 运行期视角 ──────────────────────────────────────────

   VM-exit 时拿到的永远是发生这次退出的那颗 vCPU(各架构的
   vmm_arch_exit_handler(vcpu))。多 vCPU 之后, 处理一次 exit 经常需要回答
   三个问题, 所以统一收在这里, 别在设备代码里各自摸 vm->vcpus[]：

     我是谁            vmm_vcpu_id() / vmm_vcpu_is_bsp()
     我属于哪个 VM      vmm_vcpu_vm()
     这个 VM 还有谁     vmm_vm_for_each_vcpu() / vmm_vm_vcpu()
     每颗 vCPU 在哪     vmm_vcpu_host_cpu()(-1 = 未运行)

   host_cpu 由 vmm_run_vcpu() 在每次进 guest 前用 get_current_cpu_id()
   刷新。调度器不做运行期迁移(任务入队即粘核, 见 vcpu_task_create 的说明),
   所以它同时也是「这颗 vCPU 当前被钉在哪颗核」。
*/
static inline vm_t *vmm_vcpu_vm(const vcpu_t *vcpu)
{
    return vcpu ? vcpu->vm : NULL;
}

static inline int vmm_vcpu_id(const vcpu_t *vcpu)
{
    return vcpu ? vcpu->vcpu_id : -1;
}

static inline bool vmm_vcpu_is_bsp(const vcpu_t *vcpu)
{
    return vcpu && vcpu->vcpu_id == 0;
}

/* 最近一次进/出 guest 的宿主 CPU；-1 = 还没跑过(或已退出) */
static inline int vmm_vcpu_host_cpu(const vcpu_t *vcpu)
{
    return vcpu ? vcpu->host_cpu : -1;
}

static inline struct task *vmm_vcpu_task(const vcpu_t *vcpu)
{
    return vcpu ? vcpu->task : NULL;
}

/* 按 VM 内部编号取 vCPU(越界返回 NULL) */
static inline vcpu_t *vmm_vm_vcpu(vm_t *vm, int vcpu_id)
{
    if (!vm || vcpu_id < 0 || vcpu_id >= vm->nr_vcpus)
        return NULL;
    return &vm->vcpus[vcpu_id];
}

/* 取「同一个 VM 里的另一颗 vCPU」—— 跨 VM 返回 NULL */
static inline vcpu_t *vmm_vcpu_sibling(const vcpu_t *vcpu, int vcpu_id)
{
    if (!vcpu || !vcpu->vm)
        return NULL;
    return vmm_vm_vcpu(vcpu->vm, vcpu_id);
}

/*
   遍历一个 VM 的全部 vCPU。

   注意： 只能在 VM 建好之后用(nr_vcpus 由 vmm_arch_vm_init 设置)；在
   vm_create() 之前 vm->nr_vcpus 还是 0, 循环体不会执行。
*/
#define vmm_vm_for_each_vcpu(vm, vcpu) for (vcpu_t *vcpu = (vm)->vcpus; vcpu < (vm)->vcpus + (vm)->nr_vcpus; vcpu++)

/* ── AArch64 专用汇编接口(仅 aarch64 编译时可见)──────────── */
#if ARCH_AARCH64

/*
   el2_enter_guest — 进入 EL1 guest(VHE 版本, 对标 vmlaunch/vmresume)

   保存 host callee-saved 寄存器到 vcpu->host_ctx,
   从 vcpu->r / vcpu->elr / vcpu->spsr / vcpu->sp_el1 加载 guest 状态,
   修改 HCR_EL2(TGE→0, VM→1), 安装 guest trap 向量, 然后 eret 进入 EL1。
   当 guest 陷入 EL2(el2_trap_exit)时, 保存 guest 状态并恢复 host 上下文,
   从此函数 ret 返回。
*/
void el2_enter_guest(vcpu_t *vcpu);

/*
   save_sysregs_el12   — 保存 guest EL1 系统寄存器到 buf
   restore_sysregs_el12 — 从 buf 恢复 guest EL1 系统寄存器

   使用 _el12 后缀寄存器绕过 VHE E2H 别名,
   直接访问真实 EL1 寄存器(而非 EL2 别名)。
*/
void save_sysregs_el12(void *buf);
void restore_sysregs_el12(void *buf);

/*
   set_stage2_pgd — 写入 VTTBR_EL2(Stage-2 根页表 + VMID)
*/
void set_stage2_pgd(uint64_t pgd_phys, uint32_t vmid);

#endif /* ARCH_AARCH64 */

/* ── 架构钩子(每个架构各自实现)────────────────────────────── */
/*
   前四个由 vmm_run_vcpu(vcpu.c)在每次进出 guest 时调用；每个架构在
   arch/vmx.c, el2_run.c, hext_run.c 中提供实现。

     vmm_arch_restore_guest_ctx — 进入 guest 循环前恢复架构相关上下文
     vmm_arch_enter_guest       — 执行一次 guest 入口(eret/vmlaunch/vmresume)
                                  返回 1 成功, 0 入口失败
     vmm_arch_exit_handler      — 处理一次 VM exit, 返回 EL2_* / VMX_* 状态码
     vmm_arch_save_guest_ctx    — guest 退出后保存架构相关上下文

   第五个不是主循环钩子, 而是建 VM 时的一次性钩子, 由 vm_create()(vm.c)
   调用 —— 所以它没有和上面四个排在一起, 单独列在下面。
*/
void vmm_arch_restore_guest_ctx(vcpu_t *vcpu);
int vmm_arch_enter_guest(vcpu_t *vcpu); /* 1=success, 0=entry-failed */
int vmm_arch_exit_handler(vcpu_t *vcpu);
void vmm_arch_save_guest_ctx(vcpu_t *vcpu);

/*
   vmm_arch_vm_init — 建 VM：stage-2, MMIO 总线, 虚拟设备, vCPU 数组

   注意它跑在调用者的核上(helper 模式下是 /bin/vmm-run 所在的核),
   而 vCPU 任务可能被摊到别的核 —— 凡是"每个逻辑处理器一份"的状态都不能
   在这里设, 必须在每次进 guest 前重设(见 docs/bugfix/SMP_HELPER_MODE_BUGFIX.md)。
*/
int vmm_arch_vm_init(vm_t *vm);

/*
   vmm_arch_vm_destroy — 拆 VM：与 vmm_arch_vm_init 严格逆序

   设备状态搬到按 slot 索引的静态池之后, vm_free 里那句
   `memset(vm, 0, sizeof(*vm))` 再也碰不到它们 —— 必须由这里显式归还。
   各设备自己的 destroy 必须幂等, 且对"从未 init 过的槽"安全(回滚路径上
   vm_free 会在 vm_create 失败时被调用)。
*/
void vmm_arch_vm_destroy(vm_t *vm);

/*
   vmm_arch_irq_raise — 把一个设备的中断线接到目标 vCPU 的投递机制上

   这是「设备 → 线」的唯一出口。线的含义由架构决定(见 include/vmm/vmm_virq.h)：
     aarch64 → vmm_vgic{,3}_set_pending(&vm->vgic{,3}, vcpu->vcpu_id, irq.line)
     riscv64 → vplic_set_pending(vm, irq.line)   (PLIC pending 是源级全局的,
               没有「投给某颗 vCPU」这个维度；由各 context 自行 claim)
     x86_64  → 查 guest 编的 IO-APIC 重定向表拿 vector
               → vlapic_raise_irq(vm, vcpu->vcpu_id, vector)

   注意： 参数是目标 vCPU, 不要求是当前正在运行的 vCPU —— 多 vCPU 之后,
   一颗 vCPU 在 exit 处理里给兄弟 vCPU 注入中断是常规操作(IPI, 定时器等)。
   「当前正在跑的是谁」由调用方自己知道；本函数的语义只由 target 决定。

   注意： 三个实现里不允许出现任何使能/门控判据。LAPIC 在 raise 那一刻就判
   SVR 门控, GIC/PLIC 在投递时才判 enabled —— 这个差异是可观测行为
   (控制器关闭期间的拉线是否被记住), 抽接口时不许拍平。
*/
void vmm_arch_irq_raise(vcpu_t *vcpu, virq_t irq);

/*
   vmm_vcpu_inject_irq — 从一个明确的 vCPU 视角给目标 vCPU 拉一根线

   与 vmm_arch_irq_raise 的区别只有两件事, 但都是多 vCPU 必需的：

     1. 持 target->irq_lock 覆盖「写 pending」这一段 —— 所有 VMM 侧注入
        对同一目标 vCPU 形成一个全序, 并且与目标 vCPU 的 entry/exit 同步
        (restore/save_guest_ctx)互斥, 不会出现「置 pending 与 LR 扫描
        各写一半」。
     2. 解锁后再 kick 目标 vCPU：如果它正在另一颗核上跑 guest, resched
        IPI 会把它踢成一次 VM-exit, 主循环顶部看到 need_resched 后让出
        CPU, 下一次 entry 才会真正把中断投进 LR/IRR。

   顺序语义：先进锁 → 写 pending → 释放屏障 → 再 kick。目标要么在本轮
   entry 的同步里看到 pending, 要么被 kick 出来, 下一轮看到；不存在
   「kick 到了但 pending 还不可见」的窗口。

   注意： 设备侧/架构入口侧自己给当前 vCPU 拉线时可以直接调
   vmm_arch_irq_raise()(例如每次 entry 重拉电平线)：那条路径本来就处在
   目标的次序域里(restore_guest_ctx 外层已持 irq_lock), 再套一层会死锁。
*/
void vmm_vcpu_inject_irq(vcpu_t *target, virq_t irq);

#if ARCH_X86_64
/*
   vmm_vcpu_inject_vector — 给目标 vCPU 的 vLAPIC 投一个已确定的向量

   与 vmm_vcpu_inject_irq 的区别只在「线的语义」：x86 的 guest IPI
   (ICR 写)在 ICC/IO-APIC 之外直接携带向量号, 不走 GSI → 重定向表。
   INIT/SIPI 也归 ICR 管, 但它们不是中断投递(见 vlapic.c 的 reg_write)。

   语义与 vmm_vcpu_inject_irq 相同：持 target->irq_lock 写 pending,
   解锁后 kick —— 目标在别的核上跑 guest 时会被 resched IPI 踢出来,
   下一轮 entry 由 vlapic_take_pending 取走。
*/
void vmm_vcpu_inject_vector(vcpu_t *target, uint32_t vector);
#endif

/*
   vmm_vcpu_start — 启动一颗 OFFLINE 的 AP，把入口状态填好并放行

   @entry:      AP 的入口
                aarch64: PSCI CPU_ON 的 guest 物理入口(Linux secondary_entry)
                x86_64 : SIPI 向量 << 12(实模式 CS 基址)
   @context_id: aarch64 的 PSCI context_id(Linux 传 0, 落到 AP 的 x0)；
                x86_64 不使用(传 0)

   只允许 OFFLINE → RUNNING 一次。aarch64 的 AP 任务睡在 vcpu->start 上,
   等 PSCI CPU_ON 放行；x86 的 AP 任务同样睡在 vcpu->start 上, 等 guest
   写 ICR 发 SIPI。放行动作都是 completion_complete_all()。

   返回 0 成功；-1 表示目标不在 OFFLINE(已启动/已停止)或参数非法。
*/
int vmm_vcpu_start(vcpu_t *vcpu, uint64_t entry, uint64_t context_id);

/*
   vmm_vcpu_kick — 让一颗正在运行的 vCPU 立刻退出 guest / 重新调度

   只对 VCPU_STATE_RUNNING 且 host_cpu >= 0 的 vCPU 有效；未运行(OFFLINE/
   STOPPED)的 vCPU 不需要 kick。它走 task_kick() → sched_resched_cpu(),
   因此对「宿主任务」和「guest 里的 vCPU」是同一条路径。

   vm_request_stop() 用它把停止请求从「等下次自然 exit」缩短到「立刻退出」。
*/
void vmm_vcpu_kick(vcpu_t *vcpu);

/* AP 是否已经启动过(PSCI AFFINITY_INFO / 诊断用) */
static inline int vmm_vcpu_is_online(const vcpu_t *vcpu)
{
    return vcpu && vcpu->state != VCPU_STATE_OFFLINE;
}

int vmm_run_vcpu(vcpu_t *vcpu);

/* 建一个 VM：按架构转发到 vmm_arch_vm_init()(见上面的钩子说明)。 */
int vm_create(vm_t *vm);

/* ── VM 池(kernel/vmm/vm.c)───────────────────────────────────

   从前内核里只能有一个 VM；现在是一个静态池, 见 vm.c 里那段注释。
     并发规则：跨任务只传 vmid, 不传 vm_t *, 也不做引用计数 —— 谁要操作
   某个 VM 就现场 vm_get(vmid) 取一次, 用完即放。
*/
vm_t *vm_alloc(void);        /* 取一个空闲槽位(state=LOADING)；满了返回 NULL */
vm_t *vm_get(uint32_t vmid); /* 按 vmid 查；不存在或已释放返回 NULL */
void vm_free(vm_t *vm);      /* 仅在 nr_vcpu_alive == 0 时拆；幂等 */
int vm_count_used(void);     /* 池里非 FREE 的槽位数 */

/*
   ── 每 vCPU 的生命周期记账(多 vCPU 的 last-one-out)──────────

   规则：VM 的销毁由最后一颗退出的 vCPU 负责。vcpu_task_create() 在建
   任务之前先 vm_vcpu_started()(必须先加计数, 否则新任务可能先退出)；
   建任务失败用 vm_vcpu_start_abort() 回滚(不回滚到 vm_free —— 调用方
   还要用这个 vm 走错误路径)。vcpu_task_fn() 退出时调 vm_vcpu_stopped(),
   它只在计数归零时销毁 VM。

   单 vCPU 时行为与从前完全相同；多 vCPU 时第一个退出不会拆掉还有兄弟在跑
   的 stage-2/设备。不要把 vm_vcpu_stopped() 换成直接 vm_free()。
*/
void vm_state_set(vm_t *vm, int state);
void vm_vcpu_started(vm_t *vm);
void vm_vcpu_start_abort(vm_t *vm);
void vm_vcpu_stopped(vm_t *vm);

/* ── 宿主侧 guest 生命周期(/dev/vmm 用)──────────────────────── */
/*
   vm_request_stop — 请求停止指定 VM(非阻塞)

   vCPU 任务在它的下一个安全点(guest 退出路径的循环顶部)看到标志后返回,
   由 vcpu_task_fn 收尾(vm_free)。因为是异步的, 调用后 guest 还要跑最多
   一个宿主 tick(满载约 10ms；空闲时每条 WFI 都是退出, 几乎立刻)才真正
   结束 —— 想确认请查 vm_get(vmid)->state == VM_FREE。
*/
void vm_request_stop(vm_t *vm);

/* 是否有任意 VM 在跑(单 VM 视角的粗判；精细判断用 vm_get(vmid)->state)。 */
int vmm_guest_running(void);

struct task *vcpu_task_create(vcpu_t *vcpu, uint8_t priority);

#endif /* KERNEL_VMM_H */
