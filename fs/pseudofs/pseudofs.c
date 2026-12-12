/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   fs/pseudofs/pseudofs.c — 虚拟文件系统实现

   节点表(g_pseudo_nodes[])将路径映射到内容生成器回调。
   syscall.c 通过 API 函数在各系统调用处集成此模块。

   依赖(均已在全局 CFLAGS 中)：
     -Iinclude  -Idriver  -Ikernel  -Ikernel/mm
*/

#include "fs/pseudofs.h"
#include "pseudofs_internal.h"
#include "types.h"
#include "arch.h"
#include "vmm/vmm.h" /* VMM_GUEST_LINUX_SUPPORTED：决定 /dev/vmm 是否存在 */
#include "klog.h"
#include "string.h"
#include "mm/pmm.h"
#include "task/task.h"
#include "driver/dma_buf.h" /* dma_heap_dev_ioctl / dma_buf_present */
#include "driver/ion.h"     /* ion_present */
#include "driver/tpu.h"     /* tpu_present */
#include "driver/npu.h"     /* npu_present */
#include "driver/wifi.h"    /* /proc/wifi（weak：没编 WiFi 时返回空） */
#include "task/cpu.h"
#include "arg.h" /* va_list（/proc/cpuinfo 的 per-CPU 格式化） */ /* g_cpus / g_num_cpus / AVATAR_MAX_CPUS(/proc/uptime 的 idle 列) */
#include "rt/rt_latency.h"                                        /* /proc/rtstat：R0 延迟统计 */
#include "driver/time.h"                                          /* timer_get_ns / TIMER_FREQUENCY_HZ */
#include "linux/io/epoll.h"                                       /* EPOLLIN/EPOLLOUT：pseudo_poll 的兜底返回值 */
#include "linux/syscall_trace.h"                                  /* /proc/syscalls */
#include "debug/backtrace.h"                                      /* /proc/backtrace */
#include "net/net.h"                                              /* /proc/netpoll 实验统计 */

/* ── Urandom LFSR ─────────────────────────────────────────────── */
static uint64_t g_lfsr = 0xDEADBEEFCAFEBABEULL;

static uint8_t lfsr_byte(void)
{
    g_lfsr ^= g_lfsr >> 7;
    g_lfsr ^= g_lfsr << 9;
    g_lfsr ^= g_lfsr >> 13;
    return (uint8_t)(g_lfsr & 0xFFU);
}

/* ── 内容生成器 ───────────────────────────────────────────────── */

/*
   /proc/wifi — WiFi 驱动的状态快照。

   串口在 1.5 Mbaud 下会丢字符，启动日志里的 [rtl8852be] 行经常被截断；
   这个文件让 `cat /proc/wifi` 通过 SSH 拿到完整结果，不需要重编/重抓串口。
   没编 WiFi 驱动时 weak 版本返回 0，文件为空。
*/
__attribute__((weak)) int wifi_status_dump(char *buf, size_t len)
{
    (void)buf;
    (void)len;
    return 0;
}

static int wifi_read(int nid, uint64_t off, void *buf, size_t len)
{
    static char tmp[1536];
    int total;

    (void)nid;
    total = wifi_status_dump(tmp, sizeof(tmp));
    if (total < 0)
        total = 0;
    return pfs_copy_out(off, buf, len, tmp, (size_t)total);
}

/* /dev/null */
static int null_read(int nid, uint64_t off, void *buf, size_t len)
{
    (void)nid;
    (void)off;
    (void)buf;
    (void)len;
    return 0;
}
static int null_write(int nid, const void *buf, size_t len)
{
    (void)nid;
    (void)buf;
    return (int)len;
}

/* /dev/zero */
static int zero_read(int nid, uint64_t off, void *buf, size_t len)
{
    (void)nid;
    (void)off;
    memset(buf, 0, len);
    return (int)len;
}

/* /dev/tty, /dev/console */
extern int tty_getchar_nb(char *c); /* syscall.c: drain UART + pop ring buf */
extern int termios_is_raw(void);    /* syscall.c: g_termios ICANON check */
extern int termios_do_icrnl(void);  /* syscall.c: g_termios ICRNL check */

static int tty_read(int nid, uint64_t off, void *buf, size_t len)
{
    (void)nid;
    (void)off;
    int raw = termios_is_raw();
    int do_cr = termios_do_icrnl();
    char *dst = (char *)buf;
    size_t n = 0;
    while (n < len) {
        char c;
        if (tty_getchar_nb(&c)) {
            if (do_cr && c == '\r')
                c = '\n';
            dst[n++] = c;
            if (raw || c == '\n')
                break; /* raw: 单字符; canonical: 换行截止 */
        } else {
            task_yield();
        }
    }
    return (int)n;
}
static int tty_write(int nid, const void *buf, size_t len)
{
    (void)nid;
    const char *src = (const char *)buf;
    /*
       逐字符走 klog_write, 而不是整段 —— 因为 src 可能是用户指针
       (vfs_write 的 buf 一路来自 syscall 的 regs[]), 整段输出会把裸访问
       的爆炸半径从 1 字节放大到 len 字节。逐字符至少保证单字符不被撕裂,
       且不绕过那把锁。用户指针校验在 syscall 入口那一层补。
    */
    for (size_t i = 0; i < len; i++)
        klog_write(&src[i], 1);
    return (int)len;
}

/* /dev/urandom, /dev/random */
static int rand_read(int nid, uint64_t off, void *buf, size_t len)
{
    (void)nid;
    (void)off;
    uint8_t *dst = (uint8_t *)buf;
    for (size_t i = 0; i < len; i++)
        dst[i] = lfsr_byte();
    return (int)len;
}

/*
   /proc/self/auxv —— Linux 的 ELF auxv 二进制接口。

   ncnn 在非 Android 平台上**不调用 getauxval()**，而是直接 fopen
   /proc/self/auxv 扫 AT_HWCAP（见 ncnn/src/cpu.cpp
   get_elf_hwcap_from_proc_self_auxv）。没有这个文件时 g_hwcaps=0，
   cpu_support_riscv_v() 返回 false，cpu_riscv_vlenb() 返回 0，
   RVV 卷积内核会拿 packn=0 继续算 —— 表现是 SIGSEGV @ Mat::fill。

   K3 的 X100/A100 都有 V/F/D/C；A100 还多 IME，但 IME 没有对应的
   HWCAP 位，这里不声明。
*/
static int auxv_read(int nid, uint64_t off, void *buf, size_t len)
{
    (void)nid;
#if ARCH_RISCV64
    /* Linux RISC-V: 每个 ISA 字母映射成 (1 << (letter - 'A')) */
    const uint64_t hwcap = (1UL << ('i' - 'a')) | (1UL << ('m' - 'a')) | (1UL << ('a' - 'a')) | (1UL << ('f' - 'a')) |
                           (1UL << ('d' - 'a')) | (1UL << ('c' - 'a')) | (1UL << ('v' - 'a'));
#else
    const uint64_t hwcap = 0;
#endif
    static const uint64_t auxv[] = {
        6,  4096, /* AT_PAGESZ */
        17, 100,  /* AT_CLKTCK */
        16, 0,    /* AT_HWCAP  (占位, 下面按架构替换) */
        26, 0,    /* AT_HWCAP2 */
        0,  0,    /* AT_NULL */
    };
    uint64_t tmp[sizeof(auxv) / sizeof(auxv[0])];

    for (size_t i = 0; i < sizeof(auxv) / sizeof(auxv[0]); i++)
        tmp[i] = auxv[i];
    tmp[5] = hwcap;

    return pfs_copy_out(off, buf, len, (const char *)tmp, sizeof(tmp));
}

/* /proc/self/maps — musl 启动时读取, 空文件即可 */
static int maps_read(int nid, uint64_t off, void *buf, size_t len)
{
    (void)nid;
    (void)off;
    (void)buf;
    (void)len;
    return 0;
}

static int status_read(int nid, uint64_t off, void *buf, size_t len)
{
    (void)nid;
    return pfs_self_status_read(off, buf, len);
}

static int stat_read(int nid, uint64_t off, void *buf, size_t len)
{
    (void)nid;
    return pfs_self_stat_read(off, buf, len);
}

/* /proc/version */
static int version_read(int nid, uint64_t off, void *buf, size_t len)
{
    (void)nid;
    static const char content[] = "Linux version 6.1.0-avatar (kernel@avatarOS) "
                                  "(gcc version 12.0) #1 SMP\n";
    return pfs_copy_out(off, buf, len, content, sizeof(content) - 1);
}

/*
   /proc/dri/N/name —— DRM 的传统 /proc 接口。

   librknnrt 实测会依次读 /proc/dri/0/name … /proc/dri/7/name 来认设备
   (内核 trace 抓到的, 见 docs/npu/RK3588_NPU_DRIVER.md §8)。
   格式与 Linux 一致：
       <驱动名> <major>.<minor>.<patch> <date> <desc>

   注意： 驱动名必须是 rknpu —— 它按名字匹配, 写别的(比如我们 DRM 节点上
   用的 "rknpu-avatar")会被当成"不是 RKNPU 设备"。
*/
static int dri_name_read(int nid, uint64_t off, void *buf, size_t len)
{
    (void)nid;
    static const char content[] = "rknpu 1.0.0 20260101 Avatar OS RK3588 NPU (DRM-compat shim)\n";
    return pfs_copy_out(off, buf, len, content, sizeof(content) - 1);
}

/* /proc/netpoll：net-poll 真实工作统计（实验用） */
static int netpoll_read(int nid, uint64_t off, void *buf, size_t len)
{
    (void)nid;
    char tmp[128];
    char n1[24], n2[24];
    size_t pos = 0;

    (void)u64_to_dec(n1, net_poll_iters());
    (void)u64_to_dec(n2, net_poll_busy_ns() / 1000000ULL);
    pos += (size_t)pfs_puts(tmp, pos, sizeof(tmp), "iters=");
    pos += (size_t)pfs_puts(tmp, pos, sizeof(tmp), n1);
    pos += (size_t)pfs_puts(tmp, pos, sizeof(tmp), " busy_ms=");
    pos += (size_t)pfs_puts(tmp, pos, sizeof(tmp), n2);
    pos += (size_t)pfs_puts(tmp, pos, sizeof(tmp), "\n");
    return pfs_copy_out(off, buf, len, tmp, pos);
}

/* /proc/net/dev 的一列：右对齐 8 字符写一个计数器 */
static size_t put_netstat(char *buf, size_t pos, size_t cap, uint32_t v)
{
    char nb[16];
    size_t start = pos;
    int n = u64_to_dec(nb, v);

    if (n < 0)
        n = 0;
    for (int i = n; i < 8; i++)
        pos += (size_t)pfs_puts(buf, pos, cap, " ");
    pos += (size_t)pfs_puts(buf, pos, cap, nb);
    return pos - start; /* 调用处是 pos += ...，这里只能返回"写了多少" */
}

/* /proc/net/dev：ifconfig 的统计来源（v2 格式，16 列）。
   内核没有逐包计数器，数值如实写 0 —— 至少让 ifconfig 不去报
   "can't open /proc/net/dev"，并正确列出 lo/av0/wl0。 */
static int netdev_read(int nid, uint64_t off, void *buf, size_t len)
{
    (void)nid;
    char tmp[512];
    net_info_t all[3];
    int n = 0;
    size_t pos = 0;

    for (int i = 0; i < 3; i++) {
        net_info_t t;
        bool ok = (i == 0)   ? (net_get_loop_info(&t) == 0)
                  : (i == 1) ? (net_get_info(&t) == 0)
                             : (net_get_wifi_info(&t) == 0);
        if (ok)
            all[n++] = t;
    }

    pos += (size_t)pfs_puts(
        tmp, pos, sizeof(tmp),
        "Inter-|   Receive                                                |  Transmit\n"
        " face |bytes    packets errs drop fifo frame compressed multicast|bytes    packets errs drop fifo "
        "colls carrier compressed\n");
    for (int i = 0; i < n; i++) {
        pos += (size_t)pfs_puts(tmp, pos, sizeof(tmp), "    ");
        pos += (size_t)pfs_puts(tmp, pos, sizeof(tmp), all[i].name);
        pos += (size_t)pfs_puts(tmp, pos, sizeof(tmp), ":");
        /* RX: bytes packets errs drop fifo frame compressed multicast */
        pos += put_netstat(tmp, pos, sizeof(tmp), all[i].rx_bytes);
        pos += put_netstat(tmp, pos, sizeof(tmp), all[i].rx_packets);
        for (int f = 0; f < 6; f++)
            pos += put_netstat(tmp, pos, sizeof(tmp), 0);
        /* TX: bytes packets errs drop fifo colls carrier compressed */
        pos += put_netstat(tmp, pos, sizeof(tmp), all[i].tx_bytes);
        pos += put_netstat(tmp, pos, sizeof(tmp), all[i].tx_packets);
        for (int f = 0; f < 6; f++)
            pos += put_netstat(tmp, pos, sizeof(tmp), 0);
        pos += (size_t)pfs_puts(tmp, pos, sizeof(tmp), "\n");
    }
    return pfs_copy_out(off, buf, len, tmp, pos);
}

/* /proc/uptime */

/* 把"百分之一秒"写成 "S.CC", 返回写入字节数 */
static size_t uptime_put_secs(char *dst, size_t pos, size_t cap, uint64_t cs)
{
    char nbuf[24];
    /* u64_to_dec 是"填 buf, 返回长度", 不是返回指针 —— 别拿它的返回值当字符串 */
    (void)u64_to_dec(nbuf, cs / 100);
    pos += (size_t)pfs_puts(dst, pos, cap, nbuf);
    pos += (size_t)pfs_puts(dst, pos, cap, ".");
    nbuf[0] = (char)('0' + (int)((cs % 100) / 10));
    nbuf[1] = (char)('0' + (int)(cs % 10));
    nbuf[2] = '\0';
    pos += (size_t)pfs_puts(dst, pos, cap, nbuf);
    return pos;
}

/*
   格式与 Linux 一致："<uptime秒> <idle秒>", 各两位小数。

   这里以前是写死的静态字符串 "0.00 0.00" —— 跑多久都纹丝不动(用户实测
   `cat /proc/uptime` 恒为 0.00 0.00)。硬编码本身不算错, 错在它看起来
   像"系统刚起来", 会把人往错误方向带。
*/
static int uptime_read(int nid, uint64_t off, void *buf, size_t len)
{
    (void)nid;
    char tmp[64];
    size_t pos = 0;

    /* 上电以来的单调时间。用 timer_get_ns() 而不是 g_system_ticks：
       后者是 100 Hz 的 tick 计数, 先除成秒再乘回百分秒会丢精度,
       而且 tick 在中断关闭的窗口里不一定在走。
    */
    uint64_t up_cs = timer_get_ns() / 10000000ULL; /* 纳秒 → 百分之一秒 */

    /* idle：所有核在 idle 任务上累计的 tick 数 ÷ tick 频率。
       求和而不是只看本核 —— Linux 的 /proc/uptime 第二列就是各 CPU 之和。
       记账在 sched_tick() 里(见 cpu.h 的 idle_ticks)。
    */
    uint64_t idle_ticks = 0;
    for (uint32_t i = 0; i < g_num_cpus && i < AVATAR_MAX_CPUS; i++)
        idle_ticks += g_cpus[i].idle_ticks;

    uint64_t hz = TIMER_FREQUENCY_HZ ? (uint64_t)TIMER_FREQUENCY_HZ : 100ULL;
    uint64_t idle_cs = (idle_ticks * 100ULL) / hz;

    pos = uptime_put_secs(tmp, pos, sizeof(tmp), up_cs);
    pos += (size_t)pfs_puts(tmp, pos, sizeof(tmp), " ");
    pos = uptime_put_secs(tmp, pos, sizeof(tmp), idle_cs);
    pos += (size_t)pfs_puts(tmp, pos, sizeof(tmp), "\n");

    return pfs_copy_out(off, buf, len, tmp, pos);
}

/* /proc/rtstat —— R0 延迟统计（wake→run / syscall / tick gap） */
static int rtstat_read(int nid, uint64_t off, void *buf, size_t len)
{
    (void)nid;
    char tmp[4096];
    int n = rt_latency_snprintf(tmp, sizeof(tmp));
    if (n <= 0)
        return 0;
    return pfs_copy_out(off, buf, len, tmp, (size_t)n);
}

/* /proc/mounts */
static int mounts_read(int nid, uint64_t off, void *buf, size_t len)
{
    (void)nid;
    static const char content[] = "rootfs / ext4 rw,relatime 0 0\n"
                                  "devtmpfs /dev devtmpfs rw 0 0\n"
                                  "proc /proc proc rw 0 0\n"
                                  "sysfs /sys sysfs rw 0 0\n";
    return pfs_copy_out(off, buf, len, content, sizeof(content) - 1);
}

/* /proc/meminfo — 从 PMM 动态生成 */
static int meminfo_read(int nid, uint64_t off, void *buf, size_t len)
{
    (void)nid;
    char tmp[512];
    size_t pos = 0;

    uint64_t total_kb = 0, free_kb = 0;
    if (pmm_is_initialized()) {
        total_kb = (g_pmm.total_pages * g_pmm.page_size) / 1024ULL;
        free_kb = (g_pmm.free_pages * g_pmm.page_size) / 1024ULL;
    }

    char nbuf[24];
    /* MemTotal */
    pos += (size_t)pfs_puts(tmp, pos, sizeof(tmp), "MemTotal:       ");
    u64_to_dec(nbuf, total_kb);
    pos += (size_t)pfs_puts(tmp, pos, sizeof(tmp), nbuf);
    pos += (size_t)pfs_puts(tmp, pos, sizeof(tmp), " kB\n");
    /* MemFree */
    pos += (size_t)pfs_puts(tmp, pos, sizeof(tmp), "MemFree:        ");
    u64_to_dec(nbuf, free_kb);
    pos += (size_t)pfs_puts(tmp, pos, sizeof(tmp), nbuf);
    pos += (size_t)pfs_puts(tmp, pos, sizeof(tmp), " kB\n");
    /* MemAvailable */
    pos += (size_t)pfs_puts(tmp, pos, sizeof(tmp), "MemAvailable:   ");
    pos += (size_t)pfs_puts(tmp, pos, sizeof(tmp), nbuf);
    pos += (size_t)pfs_puts(tmp, pos, sizeof(tmp), " kB\n");
    /* Stubs */
    pos += (size_t)pfs_puts(tmp, pos, sizeof(tmp),
                            "Buffers:               0 kB\n"
                            "Cached:                0 kB\n"
                            "SwapTotal:             0 kB\n"
                            "SwapFree:              0 kB\n");

    return pfs_copy_out(off, buf, len, tmp, pos);
}

/* /proc/set_ai_thread：把当前任务标记为 A100 执行类（vendor HMP 同名接口） */
static int set_ai_thread_write(int nid, const void *buf, size_t len)
{
    (void)nid;
    (void)buf;

    task_t *t = task_current();

    if (t)
        t->exec_class = 1;
    return (int)len;
}

/* /proc/cpuinfo */
extern int my_vsnprintf(char *buf, int size, const char *fmt, va_list va);

static int cpuinfo_snprintf(char *buf, int size, const char *fmt, ...)
{
    va_list va;
    int r;

    va_start(va, fmt);
    r = my_vsnprintf(buf, size, fmt, va);
    va_end(va);
    return r;
}

static int cpuinfo_read(int nid, uint64_t off, void *buf, size_t len)
{
    (void)nid;
    char tmp[1600];
    int pos = 0;

#if ARCH_AARCH64
    pos += pfs_puts(tmp, (size_t)pos, sizeof(tmp), "CPU architecture: AArch64\nHardware\t: ARM Cortex-A\n\n");
#elif ARCH_RISCV64
    pos += pfs_puts(tmp, (size_t)pos, sizeof(tmp), "CPU architecture: riscv64\nHardware\t: RISC-V\n\n");
#else
    pos += pfs_puts(tmp, (size_t)pos, sizeof(tmp), "CPU architecture: x86_64\nHardware\t: x86_64\n\n");
#endif

    for (uint32_t i = 0; i < g_num_cpus && pos < (int)sizeof(tmp) - 1; i++) {
        cpu_t *c = &g_cpus[i];
#if defined(PLATFORM_K3)
        const char *cls = c->has_h ? "x100" : "a100";
#else
        const char *cls = "generic";
#endif
        pos += cpuinfo_snprintf(tmp + pos, (int)(sizeof(tmp) - (size_t)pos),
                                "processor\t: %u\nhart\t\t: %llu\nclass\t\t: %s\nhas_h\t\t: %u\nvlenb\t\t: %llu\n\n",
                                (unsigned)i, (unsigned long long)c->hw_id, cls, (unsigned)c->has_h,
                                (unsigned long long)c->vlenb);
    }

    return pfs_copy_out(off, buf, len, tmp, (size_t)pos);
}

/* ── 节点表 ───────────────────────────────────────────────────── */

/* /proc/sys/kernel/pid_max */
static int pid_max_read(int nid, uint64_t off, void *buf, size_t len)
{
    (void)nid;
    const char *s = "4096\n";
    size_t slen = 5;
    if ((size_t)off >= slen)
        return 0;
    size_t avail = slen - (size_t)off;
    size_t copy = avail < len ? avail : len;
    memcpy(buf, s + off, copy);
    return (int)copy;
}

/*
   列：path, type, mode, rdev, read_fn, write_fn, ioctl_fn, poll_fn, close_fn

   最后两列绝大多数节点是 NULL(poll 走「总是就绪」兜底, close 无事可做),
   但照样显式写出来：这张表用的是位置初始化, 漏写会触发
   -Wmissing-field-initializers, 而且列对齐之后哪一行特殊一眼可见。
*/
/*
   /proc/syscalls — 最近走过的系统调用(环形缓冲, 见 kernel/linux/syscall_trace.c)。

   和逐条打 UART 的 [strace] 不同, 这个不受 LOG= 等级影响：环形缓冲是常开的,
   所以不需要为了看它去重编一个 LOG=debug 内核 —— 用户态程序崩了当场就能看。

   内容是"渲染那一刻"的快照, 且和 /proc/meminfo 一样每次 read 都重新生成,
   所以分多次 read 的 `cat` 可能拼到两个不同时刻的快照。调试用途, 可接受。
*/
#define SYSCALLS_PROC_LINES 128
static int syscalls_read(int nid, uint64_t off, void *buf, size_t len)
{
    static char tmp[12288];
    int total;

    (void)nid;
    total = syscall_trace_render(0, SYSCALLS_PROC_LINES, tmp, (int)sizeof(tmp));
    return pfs_copy_out(off, buf, len, tmp, (size_t)total);
}

/*
   /proc/backtrace — 当前任务的调用栈(kernel/debug/backtrace.c)。

   和 /proc/syscalls 一样不受 LOG= 等级影响, 也不需要重编：怀疑哪里
   卡住了, cat 一下就能看到这条路径是怎么调下来的。

   最上面几帧必然是 backtrace_read → vfs → syscall 入口那一串 ——
   那条路径就是这个任务此刻的内核栈, 不是噪声。往下才是调用者。
*/
static int backtrace_read(int nid, uint64_t off, void *buf, size_t len)
{
    static char tmp[4096];
    int total;

    (void)nid;
    total = backtrace_render(tmp, (int)sizeof(tmp));
    return pfs_copy_out(off, buf, len, tmp, (size_t)total);
}

static const pseudo_node_t g_nodes[] = {
    /* ── 目录 ──────────────────────────────────────────── */
    { "/dev", PSEUDO_DIR, MODE_DIR, 0, NULL, NULL, NULL, NULL, NULL, NULL, NULL },
    { "/proc", PSEUDO_DIR, MODE_DIR, 0, NULL, NULL, NULL, NULL, NULL, NULL, NULL },
    { "/proc/self", PSEUDO_DIR, MODE_DIR, 0, NULL, NULL, NULL, NULL, NULL, NULL, NULL },
    { "/proc/self/fd", PSEUDO_DIR, MODE_DIR, 0, NULL, NULL, NULL, NULL, NULL, NULL, NULL },
    { "/proc/sys", PSEUDO_DIR, MODE_DIR, 0, NULL, NULL, NULL, NULL, NULL, NULL, NULL },
    { "/proc/sys/kernel", PSEUDO_DIR, MODE_DIR, 0, NULL, NULL, NULL, NULL, NULL, NULL, NULL },
    { "/sys", PSEUDO_DIR, MODE_DIR, 0, NULL, NULL, NULL, NULL, NULL, NULL, NULL },
    /* dma-heap 在 Linux 上是个目录, 运行时 open 里面的某个堆 */
    { "/dev/dma_heap", PSEUDO_DIR, MODE_DIR, 0, NULL, NULL, NULL, NULL, NULL, NULL, NULL },
    /* librknnrt 实测扫的是 card0..card15(不是 renderD*), 两个都要有 */
    { "/dev/dri", PSEUDO_DIR, MODE_DIR, 0, NULL, NULL, NULL, NULL, NULL, NULL, NULL },
    /* DRM 的传统 /proc 接口, librknnrt 靠它认驱动名(必须是 "rknpu") */
    { "/proc/dri", PSEUDO_DIR, MODE_DIR, 0, NULL, NULL, NULL, NULL, NULL, NULL, NULL },
    { "/proc/dri/0", PSEUDO_DIR, MODE_DIR, 0, NULL, NULL, NULL, NULL, NULL, NULL, NULL },
    { "/proc/dri/0/name", PSEUDO_REG, MODE_REG, 0, dri_name_read, NULL, NULL, NULL, NULL, NULL, NULL },

    /* ── /dev 字符设备 ─────────────────────────────────── */
    { "/dev/null", PSEUDO_CHR, MODE_CHRW, (1U << 8) | 3U, null_read, null_write, NULL, NULL, NULL, NULL, NULL },
    { "/dev/zero", PSEUDO_CHR, MODE_CHRW, (1U << 8) | 5U, zero_read, null_write, NULL, NULL, NULL, NULL, NULL },
    { "/dev/tty", PSEUDO_CHR, MODE_CHRW, (5U << 8) | 0U, tty_read, tty_write, NULL, NULL, NULL, NULL, NULL },
    { "/dev/console", PSEUDO_CHR, MODE_CHRW, (5U << 8) | 1U, tty_read, tty_write, NULL, NULL, NULL, NULL, NULL },
    { "/dev/urandom", PSEUDO_CHR, MODE_CHRW, (1U << 8) | 9U, rand_read, null_write, NULL, NULL, NULL, NULL, NULL },
    { "/dev/random", PSEUDO_CHR, MODE_CHRW, (1U << 8) | 8U, rand_read, null_write, NULL, NULL, NULL, NULL, NULL },
    /* 加速器设备 */
    { "/dev/cvi-tpu0", PSEUDO_CHR, MODE_CHRW, (240U << 8) | 0U, NULL, null_write, tpu_dev_ioctl, NULL, NULL, NULL,
      NULL },
    { "/dev/ion", PSEUDO_CHR, MODE_CHRW, (10U << 8) | 56U, NULL, null_write, ion_dev_ioctl, NULL, NULL, NULL, NULL },
    { "/dev/npu", PSEUDO_CHR, MODE_CHRW, (10U << 8) | 242U, NULL, null_write, npu_dev_ioctl, NULL, NULL, NULL, NULL },
    /*
       dma-heap：官方 librknnrt 从这里分配每一块缓冲区
       (DMA_HEAP_IOCTL_ALLOC), 再以 dmabuf fd 的形式流转。详见
       docs/npu/RK3588_NPU_DRIVER.md §2。

       两个名字指向同一个堆：运行时是按名字找的, 而不同版本找的名字不同
       —— Linux 通用堆叫 "system", Rockchip 的 CMA 堆是 "rk-dma-heap-cma"。
       多挂一个别名的代价只是 g_nodes[] 里多一行, 比"名字对不上导致
       open 失败"好查得多。
    */
    { "/dev/dma_heap/system", PSEUDO_CHR, MODE_CHRW, (10U << 8) | 243U, NULL, null_write, dma_heap_dev_ioctl, NULL,
      NULL, NULL, NULL },
    { "/dev/dma_heap/cma", PSEUDO_CHR, MODE_CHRW, (10U << 8) | 244U, NULL, null_write, dma_heap_dev_ioctl, NULL, NULL,
      NULL, NULL },
    /*
       DRM 节点。

       注意： card0 是主路径, 不是 renderD128：内核 trace 抓到 librknnrt
          依次开 /dev/rknpu, /dev/dri/card0..card15, /proc/dri/N/name,
          而从没试过 renderD128(虽然它的字符串表里有 renderD)。
          光挂 renderD128 的话它连 open 都不会走到我们这儿。

       rdev 用真实的 DRM 主设备号 226：card* 是次设备号 0.., renderD* 从 128 起。

       用的是按文件的那对回调(末尾两个字段)：GEM handle 按 drm_file
       隔离, 见 pseudofs_internal.h 里的说明。前面的 ioctl_fn/close_fn 留
       NULL, 自动退回老路径的节点不受影响。
    */
    { "/dev/dri/card0", PSEUDO_CHR, MODE_CHRW, (226U << 8) | 0U, NULL, null_write, NULL, NULL, NULL,
      rknpu_drm_ioctl_file, rknpu_drm_close_file },
    { "/dev/dri/renderD128", PSEUDO_CHR, MODE_CHRW, (226U << 8) | 128U, NULL, null_write, NULL, NULL, NULL,
      rknpu_drm_ioctl_file, rknpu_drm_close_file },
    { "/dev/video0", PSEUDO_CHR, MODE_CHRW, (81U << 8) | 0U, video0_read, null_write, video0_ioctl, NULL, NULL, NULL,
      NULL },
/* guest 控制设备：宿主 shell 里的 /bin/vmm-run 打开它来启动/驱动 guest。
       只有「已实现 Linux guest 启动」的架构才有这个节点(判据同
       include/vmm/vmm.h 的 VMM_GUEST_LINUX_SUPPORTED)。
*/
#if VMM_GUEST_LINUX_SUPPORTED
    { "/dev/vmm", PSEUDO_CHR, MODE_CHRW, (10U << 8) | 200U, vmm_dev_read, vmm_dev_write, vmm_dev_ioctl, vmm_dev_poll,
      vmm_dev_close, NULL, NULL },
#endif

    /*
       /dev/rtctl：用户可配置 RT worker（模板）控制面。
       read/write 不用；全部通过 ioctl（RTW_IOC_*）完成。
    */
    { "/dev/rtctl", PSEUDO_CHR, MODE_CHRW, (10U << 8) | 201U, NULL, null_write, rtctl_dev_ioctl, NULL, NULL, NULL,
      NULL },

#if defined(PLATFORM_K3)
    /*
       /dev/tcm：K3 TCM，3 MiB / 8×384 KiB。Phase 1 只做 info + mmap；
       mmap 的特殊路径在 kernel/linux/mm/mmap.c（按 block 逐块映射，
       因为 cluster1 的物理地址在 0x2000000，和 cluster0 不连续）。
    */
    { "/dev/tcm", PSEUDO_CHR, MODE_CHRW, (10U << 8) | 202U, NULL, null_write, tcm_dev_ioctl, NULL, NULL, NULL, NULL },
#endif

    /* ── /proc 条目 ────────────────────────────────────── */
    { "/proc/self/exe", PSEUDO_LNK, MODE_LNK, 0, NULL, NULL, NULL, NULL, NULL, NULL, NULL },
    { "/proc/self/maps", PSEUDO_REG, MODE_REG, 0, maps_read, NULL, NULL, NULL, NULL, NULL, NULL },
    { "/proc/self/auxv", PSEUDO_REG, MODE_REG, 0, auxv_read, NULL, NULL, NULL, NULL, NULL, NULL },
    { "/proc/self/stat", PSEUDO_REG, MODE_REG, 0, stat_read, NULL, NULL, NULL, NULL, NULL, NULL },
    { "/proc/self/status", PSEUDO_REG, MODE_REG, 0, status_read, NULL, NULL, NULL, NULL, NULL, NULL },
    { "/proc/version", PSEUDO_REG, MODE_REG, 0, version_read, NULL, NULL, NULL, NULL, NULL, NULL },
    { "/proc/uptime", PSEUDO_REG, MODE_REG, 0, uptime_read, NULL, NULL, NULL, NULL, NULL, NULL },
    { "/proc/netpoll", PSEUDO_REG, MODE_REG, 0, netpoll_read, NULL, NULL, NULL, NULL, NULL, NULL },
    { "/proc/net", PSEUDO_DIR, MODE_DIR, 0, NULL, NULL, NULL, NULL, NULL, NULL, NULL },
    { "/proc/net/dev", PSEUDO_REG, MODE_REG, 0, netdev_read, NULL, NULL, NULL, NULL, NULL, NULL },
    { "/proc/rtstat", PSEUDO_REG, MODE_REG, 0, rtstat_read, NULL, NULL, NULL, NULL, NULL, NULL },
    { "/proc/rtworkers", PSEUDO_REG, MODE_REG, 0, rtworkers_read, NULL, NULL, NULL, NULL, NULL, NULL },
    { "/proc/mounts", PSEUDO_REG, MODE_REG, 0, mounts_read, NULL, NULL, NULL, NULL, NULL, NULL },
    /* 最近走过的 syscall。崩了先 cat 这个 —— 不需要重编, 不需要事先开开关。 */
    { "/proc/syscalls", PSEUDO_REG, MODE_REG, 0, syscalls_read, NULL, NULL, NULL, NULL, NULL, NULL },
    /* 当前任务的调用栈。同上, 常开。 */
    { "/proc/backtrace", PSEUDO_REG, MODE_REG, 0, backtrace_read, NULL, NULL, NULL, NULL, NULL, NULL },
    { "/proc/meminfo", PSEUDO_REG, MODE_REG, 0, meminfo_read, NULL, NULL, NULL, NULL, NULL, NULL },
    { "/proc/wifi", PSEUDO_REG, MODE_REG, 0, wifi_read, NULL, NULL, NULL, NULL, NULL, NULL },
    { "/proc/cpuinfo", PSEUDO_REG, MODE_REG, 0, cpuinfo_read, NULL, NULL, NULL, NULL, NULL, NULL },
    { "/proc/set_ai_thread", PSEUDO_REG, MODE_REG, 0, NULL, set_ai_thread_write, NULL, NULL, NULL, NULL, NULL },
    { "/proc/sys/kernel/pid_max", PSEUDO_REG, MODE_REG, 0, pid_max_read, NULL, NULL, NULL, NULL, NULL, NULL },
};

#define NODE_COUNT ((int)(sizeof(g_nodes) / sizeof(g_nodes[0])))

int pfs_node_count(void)
{
    return NODE_COUNT;
}

const pseudo_node_t *pfs_node_at(int nid)
{
    if (nid < 0 || nid >= NODE_COUNT)
        return NULL;
    return &g_nodes[nid];
}

/*
   可选服务节点是否可见。节点表本身保持编译期固定(nid 就是表下标,
   open/read/ioctl 全都直接用它), 只在查找和目录枚举时过滤 —— 这样
   移除 #if DRIVER_* 不会改变 nid 的含义。
*/
bool pfs_node_available(const pseudo_node_t *node)
{
    if (node == NULL)
        return false;

    const char *p = node->path;
    if (pfs_strncmp(p, "/dev/dma_heap", 13) == 0)
        return dma_buf_present();
    if (pfs_strncmp(p, "/dev/dri", 8) == 0)
        return npu_present();
    if (pfs_strncmp(p, "/proc/dri", 9) == 0)
        return npu_present();
    if (pfs_strcmp(p, "/dev/ion") == 0)
        return ion_present();
    if (pfs_strcmp(p, "/dev/cvi-tpu0") == 0)
        return tpu_present();
    return true;
}

/* ── 内部辅助 ─────────────────────────────────────────────────── */

static int find_node(const char *path)
{
    for (int i = 0; i < NODE_COUNT; i++) {
        if (!pfs_node_available(&g_nodes[i]))
            continue;
        if (pfs_strcmp(g_nodes[i].path, path) == 0)
            return i;
    }
    return -1;
}

/* 节点路径的最后一个分量(即名称) */
const char *pfs_node_name(const pseudo_node_t *n)
{
    const char *p = n->path, *last = n->path;
    while (*p) {
        if (*p == '/')
            last = p + 1;
        p++;
    }
    return last;
}

/* ── 公共 API ─────────────────────────────────────────────────── */

int pseudo_open(const char *abspath)
{
    if (!abspath)
        return -1;
    /* /proc/self/fd/<N> 归并到 /proc/self/fd 目录节点 */
    if (pfs_strncmp(abspath, "/proc/self/fd/", 14) == 0)
        return find_node("/proc/self/fd");

    /* /proc/<pid>  或  /proc/<pid>/status */
    uint32_t pid;
    const char *rest;
    if (pfs_parse_proc_pid(abspath, &pid, &rest)) {
        if (*rest == '\0') /* /proc/<pid> */
            return (int)(DYNC_PID_DIR_BASE + pid);
        if (pfs_strcmp(rest, "/status") == 0) /* /proc/<pid>/status */
            return (int)(DYNC_PID_STAT_BASE + pid);
        if (pfs_strcmp(rest, "/stat") == 0) /* /proc/<pid>/stat */
            return (int)(DYNC_PID_PSTAT_BASE + pid);
    }

    return find_node(abspath);
}

int pseudo_read(int nid, uint64_t *off, void *buf, size_t len)
{
    if (!buf || !off)
        return -PFS_EINVAL;

    /* 动态 /proc/<pid>/stat */
    if (nid >= DYNC_PID_PSTAT_BASE) {
        uint32_t pid = (uint32_t)(nid - DYNC_PID_PSTAT_BASE);
        int rc = pfs_pid_stat_read(pid, *off, buf, len);
        if (rc > 0)
            *off += (uint64_t)rc;
        return rc;
    }

    /* 动态 /proc/<pid>/status */
    if (nid >= DYNC_PID_STAT_BASE) {
        uint32_t pid = (uint32_t)(nid - DYNC_PID_STAT_BASE);
        int rc = pfs_pid_status_read(pid, *off, buf, len);
        if (rc > 0)
            *off += (uint64_t)rc;
        return rc;
    }
    /* 动态 /proc/<pid> 目录：无内容可读 */
    if (nid >= DYNC_PID_DIR_BASE)
        return 0;

    if (nid < 0 || nid >= NODE_COUNT)
        return -PFS_EINVAL;
    const pseudo_node_t *n = &g_nodes[nid];
    if (!n->read_fn)
        return 0; /* 空文件 */
    int rc = n->read_fn(nid, *off, buf, len);
    if (rc > 0)
        *off += (uint64_t)rc;
    return rc;
}

int pseudo_write(int nid, const void *buf, size_t len)
{
    if (nid < 0 || nid >= NODE_COUNT || !buf)
        return -PFS_EINVAL;
    const pseudo_node_t *n = &g_nodes[nid];
    if (!n->write_fn)
        return -PFS_EINVAL;
    return n->write_fn(nid, buf, len);
}

int pseudo_ioctl(int nid, uint64_t req, void *argp)
{
    if (nid < 0 || nid >= NODE_COUNT)
        return -PFS_EINVAL;
    const pseudo_node_t *n = &g_nodes[nid];
    if (!n->ioctl_fn)
        return -PFS_ENOSYS;
    return n->ioctl_fn(nid, (uint32_t)req, argp);
}

uint32_t pseudo_poll(int nid)
{
    /* 无 poll_fn 的节点保持老行为：永远可读可写。
       这与 vfs_poll() 在没有 ops->poll 时的兜底一致。
    */
    if (nid < 0 || nid >= NODE_COUNT)
        return EPOLLIN | EPOLLOUT;
    const pseudo_node_t *n = &g_nodes[nid];
    if (!n->poll_fn)
        return EPOLLIN | EPOLLOUT;
    return n->poll_fn(nid);
}

int pseudo_close(int nid)
{
    if (nid < 0 || nid >= NODE_COUNT)
        return 0;
    const pseudo_node_t *n = &g_nodes[nid];
    if (!n->close_fn)
        return 0;
    return n->close_fn(nid);
}

/*
   「按打开的文件」版本的 ioctl / close。见 pseudofs_internal.h 里
   ioctl_file_fn 的说明 —— 只有需要 per-open 状态的节点(DRM 渲染节点)
   才实现 *_file_fn, 其余节点自动退回上面那对老回调。
*/
int pseudo_ioctl_file(void *file, int nid, uint64_t req, void *argp)
{
    if (nid < 0 || nid >= NODE_COUNT)
        return -PFS_EINVAL;
    const pseudo_node_t *n = &g_nodes[nid];
    /* 同样截 32 位 —— 理由见 kernel/linux/fs/ioctl.c 里那段说明。
       syscall 层已经截过一次, 这里是防别的调用者直接进来。
    */
    if (n->ioctl_file_fn)
        return n->ioctl_file_fn(file, (uint32_t)req, argp);
    if (!n->ioctl_fn)
        return -PFS_ENOSYS;
    return n->ioctl_fn(nid, (uint32_t)req, argp);
}

int pseudo_close_file(void *file, int nid)
{
    if (nid < 0 || nid >= NODE_COUNT)
        return 0;
    const pseudo_node_t *n = &g_nodes[nid];
    if (n->close_file_fn)
        return n->close_file_fn(file);
    if (!n->close_fn)
        return 0;
    return n->close_fn(nid);
}

int pseudo_stat_path(const char *abspath, struct kernel_stat *st)
{
    if (!abspath || !st)
        return -PFS_EINVAL;
    /* /proc/self/fd/<N> */
    if (pfs_strncmp(abspath, "/proc/self/fd/", 14) == 0) {
        int nid = find_node("/proc/self/fd");
        if (nid >= 0) {
            pseudo_fill_stat(nid, st);
            return 0;
        }
    }

    /* /proc/<pid>  或  /proc/<pid>/status */
    uint32_t pid;
    const char *rest;
    if (pfs_parse_proc_pid(abspath, &pid, &rest)) {
        return pfs_stat_pid_path(pid, rest, st);
    }

    int nid = find_node(abspath);
    if (nid < 0)
        return -PFS_ENOENT;
    pseudo_fill_stat(nid, st);
    return 0;
}

void pseudo_fill_stat(int nid, struct kernel_stat *st)
{
    memset(st, 0, sizeof(*st));
    if (nid < 0 || nid >= NODE_COUNT)
        return;
    const pseudo_node_t *n = &g_nodes[nid];
    st->st_dev = 5; /* 虚拟设备号 */
    st->st_ino = (uint64_t)(unsigned)nid + 1U;
    st->st_mode = n->mode;
    st->st_nlink = 1;
    st->st_blksize = 4096;
    st->st_rdev = (uint64_t)n->rdev;
    /* 目录和符号链接给个合理的 size */
    if (n->type == PSEUDO_LNK)
        st->st_size = 64;
    if (n->type == PSEUDO_DIR)
        st->st_size = 4096;
}

int pseudo_readlink(const char *abspath, char *buf, size_t bufsz)
{
    if (!abspath || !buf || !bufsz)
        return -PFS_EINVAL;

    /* /proc/self/exe → 当前进程的可执行路径 */
    if (pfs_strcmp(abspath, "/proc/self/exe") == 0) {
        task_t *t = task_current();
        const char *exe = (t && t->mm->exe_path[0]) ? t->mm->exe_path : "/unknown";
        size_t n = pfs_strlen(exe);
        size_t copy = n < bufsz ? n : bufsz;
        memcpy(buf, exe, copy);
        return (int)copy;
    }

    /* /proc/self/fd/<N> → 合成路径(仅 0/1/2) */
    if (pfs_strncmp(abspath, "/proc/self/fd/", 14) == 0) {
        int fdnum = 0;
        const char *p = abspath + 14;
        while (*p >= '0' && *p <= '9')
            fdnum = fdnum * 10 + (*p++ - '0');

        const char *target = NULL;
        if (fdnum == 0)
            target = "/dev/stdin";
        else if (fdnum == 1)
            target = "/dev/stdout";
        else if (fdnum == 2)
            target = "/dev/stderr";

        if (target) {
            size_t n = pfs_strlen(target);
            size_t copy = n < bufsz ? n : bufsz;
            memcpy(buf, target, copy);
            return (int)copy;
        }
        return -PFS_ENOENT;
    }

    return -PFS_EINVAL;
}

int pseudo_getdents(int nid, uint64_t *off, void *buf, size_t bufsz)
{
    return pfs_getdents_node(nid, off, buf, bufsz);
}
