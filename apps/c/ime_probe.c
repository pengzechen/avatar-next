/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   apps/c/ime_probe.c — SpacemiT IME `vmadot` 存在性探针（Phase 0）

   只回答一个问题：目标 class 上 `vmadot` 是否可执行（SIGILL 与否）。
   不做数值对拍；数值语义等 Phase 3 的 ime_bench。

   K3 的公开资料有冲突：仓库内厂商 EP 文档说 A100(8–15) 有 IME；
   公开 K3 IME2 逆向说 vmadot 在 X100(0–7) 有效、A100 SIGILL。
   所以必须分两次跑：

     /bin/ime-probe x100    // 不标记 AI，pin CPU0
     /bin/ime-probe a100    // 标记 AI，worker pin CPU8

   编码（来自公开 IME2 实测）：
     vsetvli t5, t0, e8, m1, ta, ma   = 0x0c02ff57
     vmadot  v0, v2, v4 (ss, vm=1)    = 0xe241302b

   vmadot 结果不落内存；只要不 SIGILL 就说明指令存在。
*/

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

static sigjmp_buf g_jb;

static void on_sigill(int sig)
{
    (void)sig;
    siglongjmp(g_jb, 1);
}

static int mark_ai(void)
{
    int fd = open("/proc/set_ai_thread", O_WRONLY);
    int rc;

    if (fd < 0)
        return -1;
    rc = (int)write(fd, "1", 1);
    close(fd);
    return rc == 1 ? 0 : -2;
}

static int pin_cpu(int cpu)
{
    cpu_set_t set;

    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    int rc = sched_setaffinity(0, sizeof(set), &set);
    if (rc == 0)
        usleep(20000); /* 阻塞再唤醒，让调度器按新 cpu_affinity 入队 */
    return rc;
}

static int getcpu(void)
{
    unsigned cpu = 0;

    if (syscall(SYS_getcpu, &cpu, NULL, NULL) != 0)
        return -1;
    return (int)cpu;
}

/* 返回 1 = 指令执行成功，0 = SIGILL */
static int try_vmadot(void)
{
    if (sigsetjmp(g_jb, 1) != 0)
        return 0;

    __asm__ volatile(
        ".option push\n"
        ".option norvc\n"
        ".align 3\n"
        "li t0, 32\n"
        ".word 0x0c02ff57\n" /* vsetvli t5, t0, e8, m1, ta, ma */
        ".word 0xe241302b\n" /* vmadot  v0, v2, v4 (signed x signed) */
        ".option pop\n"
        :
        :
        : "t0", "t5", "memory");

    return 1;
}

struct test_arg {
    int ok;
    int pin_rc;
    int pin_err;
    int actual_cpu;
};

static void *a100_worker(void *p)
{
    struct test_arg *a = (struct test_arg *)p;

    a->pin_rc = pin_cpu(8);
    a->pin_err = errno;
    if (a->pin_rc != 0) {
        /* 如果 worker 没有继承 AI class，自己再标一次 */
        (void)mark_ai();
        a->pin_rc = pin_cpu(8);
        a->pin_err = errno;
    }
    if (a->pin_rc != 0)
        return NULL;

    a->actual_cpu = getcpu();
    if (a->actual_cpu != 8) {
        a->ok = 0;
        return NULL;
    }

    a->ok = try_vmadot();
    return NULL;
}

static void install_handler(void)
{
    struct sigaction sa;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_sigill;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGILL, &sa, NULL);
}

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "x100";

    install_handler();

    if (strcmp(mode, "x100") == 0) {
        int rc = pin_cpu(0);
        int err = errno;
        int ok;

        if (rc != 0) {
            printf("ime: x100 pin cpu0 failed rc=%d errno=%d (%s)\n", rc, err, strerror(err));
            return 2;
        }
        {
            int actual = getcpu();
            if (actual != 0) {
                printf("ime: x100 pin cpu0 failed actual cpu=%d\n", actual);
                return 2;
            }
            ok = try_vmadot();
            printf("ime: x100 cpu=%d vmadot=%s\n", actual, ok ? "OK" : "SIGILL");
        }
        return ok ? 0 : 1;
    }

    if (strcmp(mode, "a100") == 0) {
        struct test_arg a;
        pthread_t th;

        memset(&a, 0, sizeof(a));
        if (mark_ai() != 0) {
            printf("ime: a100 mark AI failed\n");
            return 2;
        }
        if (pthread_create(&th, NULL, a100_worker, &a) != 0) {
            printf("ime: a100 pthread_create failed: %s\n", strerror(errno));
            return 2;
        }
        pthread_join(th, NULL);

        if (a.pin_rc != 0) {
            printf("ime: a100 pin cpu8 failed rc=%d errno=%d (%s)\n", a.pin_rc, a.pin_err,
                   strerror(a.pin_err));
            return 2;
        }
        printf("ime: a100 cpu=%d vmadot=%s\n", a.actual_cpu, a.ok ? "OK" : "SIGILL");
        return a.ok ? 0 : 1;
    }

    printf("usage: %s x100|a100\n", argv[0]);
    return 2;
}
