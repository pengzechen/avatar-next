/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   kernel/task/riscv64/cpu_startup.c — RISC-V BSP / 次级核启动

   通用 CPU 管理留在 kernel/task/cpu.c；这里只放架构相关部分：
   SBI HSM hart_start(不支持时回退到 release 表 + IPI)、hartid 推导，
   以及 SMP 自检的 RISC-V 部分。
*/

#include "task/cpu.h"
#include "task/task.h"
#include "task/sched.h"
#include "assert.h"
#include "klog.h"
#include "string.h"
#include "arch.h"
#include "barrier.h"
#include "driver/time.h"
#include "driver/irq.h"
#include "exception.h"           /* arch_irq_enable */
#include "mm/mm_vm.h"            /* phys_to_virt */
#include "arch/riscv64/sbi.h"    /* sbi_hart_start / sbi_send_ipi(HSM/IPI) */
#include "arch/riscv64/sysreg.h" /* CSR_SET / WRITE_STVEC */

/* OpenSBI/HSM 入口传入的 boot hartid；link.ld 为 .text.boot 提供低地址别名 */
volatile uint64_t riscv64_boot_hartid;

extern void trap_vector(void);
extern const uint64_t riscv64_hart_release_phys;
extern const uint64_t riscv64_secondary_start_phys;

/*
   反查真正的 BSP hart。

   为什么不能直接用 riscv64_boot_hartid：这个值来自 boot.S 保存的 a0，
   而 U-Boot 的 `go` 走的是 RISC-V C ABI —— entry(argc, argv)，a0 是
   argc（`go 0x...` 时为 1），不是 hartid。只有 `booti` 那条路才按 Linux
   启动协议传 hartid。
   拿错的后果：cpu_bring_up_all() 会去 hart_start 正在跑 BSP 的那颗核，
   第一次就失败，然后退化到 IPI，剩下的核一颗也起不来。

   SBI HSM 的 hart_get_status 能区分：当前 hart = STARTED，其余被
   OpenSBI 停在 STOPPED。
*/
static uint64_t riscv_detect_bsp_hart(uint64_t a0_hint)
{
    uint64_t only = a0_hint;
    int started = 0;

    for (uint64_t h = 0; h < (uint64_t)AVATAR_MAX_CPUS; h++) {
        uint64_t state = 0;

        if (sbi_hart_get_status(h, &state) != SBI_SUCCESS || state != SBI_HSM_STATE_STARTED)
            continue;
        only = h;
        started++;
    }

    /*
       只有一颗 STARTED：这是 U-Boot `go` 的路径（其余 hart 被 OpenSBI
       停在 STOPPED），a0 是 argc 不能信，返回查到的那颗。

       多颗 STARTED：OpenSBI/QEMU 把**所有** hart 都放进 _start，输掉
       claim 的核在 secondary_park 里 poll release 表 —— 从 HSM 角度看
       它们也是 STARTED。这种启动方式下 a0 就是 hartid，信 a0。
       （QEMU 的 SMP 回归依赖这一条。）
    */
    return (started == 1) ? only : a0_hint;
}

#if defined(PLATFORM_K3)
/*
   K3 A100（hart 8–15）上线探测。

   A100 和 X100 在同一个 SoC 里，但：
     - 没有 H 扩展（kernel 的 hstatus 访问要后处理）；
     - VLEN=1024（X100 是 256）。
   所以第一步只做“能启动 + 能读到 vlenb”，启动后停在 WFI，不接调度器。
   探测入口是 boot.S 的 k3_ai_probe_entry（hart >= 8 时由次级核入口直接
   跳过去），结果写在 .data.boot 的 k3_ai_probe_state 里，并带一个最小
   trap 向量：异常只记录 scause/sepc，不会把整机带挂。
*/
struct k3_ai_probe_state {
    uint64_t hart;
    uint64_t vlenb;
    uint64_t reached;
    uint64_t done;
    uint64_t trap_hit;
    uint64_t trap_cause;
    uint64_t trap_pc;
};

/* .rodata 里存的是 k3_ai_probe_state 的物理地址（低地址区） */
extern const uint64_t k3_ai_probe_state_phys;

static volatile struct k3_ai_probe_state *k3_ai_state(void)
{
    return (volatile struct k3_ai_probe_state *)phys_to_virt(k3_ai_probe_state_phys);
}

#define K3_AI_FIRST_HART 8U

static void k3_probe_ai_harts(void)
{
    volatile struct k3_ai_probe_state *p = k3_ai_state();
    uint64_t hart = K3_AI_FIRST_HART;
    uint64_t state = 0;
    long ret;

    p->hart = 0;
    p->vlenb = 0;
    p->reached = 0;
    p->done = 0;
    p->trap_hit = 0;
    p->trap_cause = 0;
    p->trap_pc = 0;
    wmb();

    sbi_hart_get_status(hart, &state);
    ret = sbi_hart_start(hart, riscv64_secondary_start_phys, hart);
    KLOG_INFO("[ai] hart=%llu start ret=%ld state_before=%llu\n", (unsigned long long)hart, ret,
              (unsigned long long)state);

    for (uint64_t spin = 0; spin < 200000000ULL; spin++) {
        if (p->done)
            break;
        __asm__ volatile("nop");
    }

    sbi_hart_get_status(hart, &state);
    KLOG_INFO("[ai] hart=8 state=%llu reached=%llu done=%llu trap=%llu cause=0x%llx pc=0x%llx vlenb=%llu\n",
              (unsigned long long)state, (unsigned long long)p->reached, (unsigned long long)p->done,
              (unsigned long long)p->trap_hit, (unsigned long long)p->trap_cause, (unsigned long long)p->trap_pc,
              (unsigned long long)p->vlenb);
}
#endif

uint64_t arch_cpu_bsp_hw_id(void)
{
    static bool detected;

    if (!detected) {
        detected = true;
        uint64_t hint = riscv64_boot_hartid;
        riscv64_boot_hartid = riscv_detect_bsp_hart(hint);
        KLOG_INFO("[cpu] RISC-V BSP hart=%llu (a0 hint=%llu)\n", (unsigned long long)riscv64_boot_hartid,
                  (unsigned long long)hint);
    }

    return arch_cpu_hw_id();
}

void cpu_secondary_bootstrap(uint32_t cpu_id)
{
    cpu_t *c = &g_cpus[cpu_id];

    arch_cpu_self_set(c);
    CSR_SET(sstatus, 1UL << 18); /* SUM */
    WRITE_STVEC((uint64_t)trap_vector);

    cpu_idle_task_init(c);
    timer_init_secondary();

    /* resched IPI：必须在 online 之前装好, 否则 BSP 发来的 kick 会丢。 */
    cpu_ipi_init();

    wmb();
    c->online = true;

    arch_irq_enable();
    for (;;) {
        sched_check_and_yield();
        arch_cpu_idle_wait();
    }
}

void cpu_bring_up_all(void)
{
    if (CONFIG_SMP_CPUS <= 1U)
        return;

#if defined(PLATFORM_SG2002)
    KLOG_WARN("[cpu] RISC-V SMP bringup disabled on SG2002 for now\n");
    return;
#endif

    KLOG_SMP("[cpu] RISC-V SMP bringup: CONFIG_SMP_CPUS=%u boot_hart=%llu\n", (unsigned)CONFIG_SMP_CPUS,
             (unsigned long long)riscv64_boot_hartid);
    volatile uint64_t *hart_release = (volatile uint64_t *)phys_to_virt(riscv64_hart_release_phys);
    uint64_t entry_phys = riscv64_secondary_start_phys;
    bool hsm_unavailable = false;

    for (uint32_t i = 1; i < CONFIG_SMP_CPUS && i < AVATAR_MAX_CPUS; i++) {
        cpu_t *c = &g_cpus[i];
        uint64_t hartid = i - 1U;
        if (hartid == riscv64_boot_hartid)
            hartid = CONFIG_SMP_CPUS - 1U;

        memset(c, 0, sizeof(*c));
        c->cpu_id = i;
        c->hw_id = hartid;
        c->online = false;
        sched_rq_init(c);
        spinlock_irq_init(&c->rq_lock);

        KLOG_SMP("[cpu] start/release cpu=%u hart=%llu\n", i, (unsigned long long)c->hw_id);

        hart_release[c->hw_id] = (uint64_t)i + 1ULL;
        wmb();

        if (!hsm_unavailable) {
            long ret = sbi_hart_start(c->hw_id, entry_phys, i);
            KLOG_SMP("[cpu] SBI hart_start cpu=%u ret=%ld\n", i, ret);
            if (ret != SBI_SUCCESS)
                hsm_unavailable = true;
        }

        long ipi_ret = hsm_unavailable ? sbi_send_ipi(c->hw_id) : SBI_SUCCESS;
        if (hsm_unavailable && ipi_ret != SBI_SUCCESS) {
            KLOG_WARN("[cpu] SBI send_ipi hart=%llu ret=%ld\n", (unsigned long long)c->hw_id, ipi_ret);
        }

        uint64_t spin = 0;
        while (!c->online) {
            __asm__ volatile("nop");
            if (++spin > 100000000ULL) {
                KLOG_ERROR("[cpu] timeout waiting for cpu%u hart=%llu online\n", i, (unsigned long long)c->hw_id);
                break;
            }
        }
        if (c->online) {
            g_num_cpus++;
            KLOG_SMP("[cpu] cpu%u online (hart=%llu)\n", i, (unsigned long long)c->hw_id);
        }
    }

    KLOG_SMP("[cpu] RISC-V SMP bringup done: %u CPU(s) online\n", (unsigned)g_num_cpus);

#if defined(PLATFORM_K3)
    /* X100 起来之后，探测 A100（hart 8–15） */
    k3_probe_ai_harts();
#endif
}

/* ── SMP 自检的 RISC-V 部分 ─────────────────────────────── */

void arch_cpu_smp_test_begin(void)
{
    /* 与 AArch64 同理：调用点还在关中断的 boot 上下文里。 */
    arch_irq_enable();
}

void arch_cpu_smp_test_diag_begin(void)
{}

void arch_cpu_smp_test_diag_round(uint32_t round)
{
    (void)round;
}
