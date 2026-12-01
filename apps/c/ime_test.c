/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   apps/c/ime_test.c — SpacemiT IME `vmadot` 数值正确性测试

   先只做一件事：用固定的 A[4x8] / B[4x8] int8，执行
     C[4x4] += A * B^T
   然后把 v0/v1 里的 16 个 int32 结果和标量参考逐元素对比。

   语义（公开 IME2 实测）：
     vmadot vd, vs1, vs2:
       C[i][j] += sum_k A[i][k] * B[j][k]
     A 在 vs1（行主序 4x8），B 在 vs2（行主序 4x8），
     C 在 vd:vd+1（4x4 int32，行主序）。

   指令编码：
     vsetvli t0, 32, e8, m1, ta, ma
     vle8.v  v2, (A)
     vle8.v  v4, (B)
     .word   0xe241302b      // vmadot v0, v2, v4 (ss)
     vsetvli t0, 16, e32, m2, ta, ma
     vse32.v v0, (C)

   跑法（root）：
     ime-test x100
     ime-test a100
*/

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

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
    int rc;

    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    rc = sched_setaffinity(0, sizeof(set), &set);
    if (rc == 0)
        usleep(20000);
    return rc;
}

static int getcpu(void)
{
    unsigned cpu = 0;

    if (syscall(SYS_getcpu, &cpu, NULL, NULL) != 0)
        return -1;
    return (int)cpu;
}

static int8_t g_a[32] __attribute__((aligned(16)));
static int8_t g_b[32] __attribute__((aligned(16)));
static int32_t g_c[16] __attribute__((aligned(16)));
static int32_t g_ref[16] __attribute__((aligned(16)));

static void fill_inputs(void)
{
    for (int i = 0; i < 32; i++) {
        g_a[i] = (int8_t)(((i * 7 + 3) % 63) - 31);
        g_b[i] = (int8_t)(((i * 11 + 5) % 61) - 30);
    }
    memset(g_c, 0, sizeof(g_c));
    memset(g_ref, 0, sizeof(g_ref));

    for (int i = 0; i < 4; i++) {
        for (int j = 0; j < 4; j++) {
            int32_t sum = 0;
            for (int k = 0; k < 8; k++)
                sum += (int32_t)g_a[i * 8 + k] * (int32_t)g_b[j * 8 + k];
            g_ref[i * 4 + j] = sum;
        }
    }
}

extern void ime_vmadot_tile(const int8_t *a, const int8_t *b, int32_t *c);

static void run_vmadot(void)
{
    ime_vmadot_tile(g_a, g_b, g_c);
}

static int check(void)
{
    int bad = 0;

    for (int i = 0; i < 16; i++) {
        if (g_c[i] != g_ref[i]) {
            if (bad < 4)
                printf("ime-test: C[%d] got %d want %d\n", i, g_c[i], g_ref[i]);
            bad++;
        }
    }
    return bad;
}

static int do_test(void)
{
    fill_inputs();
    run_vmadot();
    return check();
}

extern void ime_vmadot_tile_a100(const int8_t *a, const int8_t *b, int32_t *c);

static int8_t g_a100_a[128] __attribute__((aligned(16)));
static int8_t g_a100_b[128] __attribute__((aligned(16)));
static int32_t g_a100_c[64] __attribute__((aligned(16)));
static int32_t g_a100_ref[64] __attribute__((aligned(16)));

static void fill_a100(void)
{
    for (int i = 0; i < 128; i++) {
        g_a100_a[i] = (int8_t)(((i * 7 + 3) % 63) - 31);
        g_a100_b[i] = (int8_t)(((i * 11 + 5) % 61) - 30);
    }
    memset(g_a100_c, 0, sizeof(g_a100_c));
    memset(g_a100_ref, 0, sizeof(g_a100_ref));

    for (int i = 0; i < 8; i++) {
        for (int j = 0; j < 8; j++) {
            int32_t sum = 0;
            for (int k = 0; k < 16; k++)
                sum += (int32_t)g_a100_a[i * 16 + k] * (int32_t)g_a100_b[j * 16 + k];
            g_a100_ref[i * 8 + j] = sum;
        }
    }
}

static int check_a100(void)
{
    int bad = 0;

    for (int i = 0; i < 64; i++) {
        if (g_a100_c[i] != g_a100_ref[i]) {
            if (bad < 4)
                printf("ime-test: A100 C[%d] got %d want %d\n", i, g_a100_c[i], g_a100_ref[i]);
            bad++;
        }
    }
    return bad;
}

static int do_test_a100(void)
{
    fill_a100();
    ime_vmadot_tile_a100(g_a100_a, g_a100_b, g_a100_c);
    return check_a100();
}

struct test_arg {
    int cpu;
    int rc;
    int bad;
    int actual;
};

static void *a100_worker(void *p)
{
    struct test_arg *a = (struct test_arg *)p;

    a->rc = pin_cpu(a->cpu);
    a->actual = getcpu();
    if (a->rc != 0 || a->actual != a->cpu)
        return NULL;
    a->bad = do_test_a100();
    return NULL;
}

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "x100";

    if (geteuid() != 0) {
        printf("ime-test: must run as root\n");
        return 1;
    }

    if (strcmp(mode, "x100") == 0) {
        int rc = pin_cpu(0);
        int actual = getcpu();
        int bad;

        if (rc != 0 || actual != 0) {
            printf("ime-test: x100 pin failed rc=%d errno=%d actual=%d\n", rc, errno, actual);
            return 2;
        }
        bad = do_test();
        printf("ime-test: x100 cpu=%d %s (%d/16 mismatches)\n", actual, bad ? "FAIL" : "PASS", bad);
        return bad ? 1 : 0;
    }

    if (strcmp(mode, "a100") == 0) {
        struct test_arg a;
        pthread_t th;

        memset(&a, 0, sizeof(a));
        a.cpu = 8;
        if (mark_ai() != 0) {
            printf("ime-test: a100 mark AI failed\n");
            return 2;
        }
        if (pthread_create(&th, NULL, a100_worker, &a) != 0) {
            printf("ime-test: a100 pthread_create failed: %s\n", strerror(errno));
            return 2;
        }
        pthread_join(th, NULL);
        if (a.rc != 0 || a.actual != 8) {
            printf("ime-test: a100 pin failed rc=%d errno=%d actual=%d\n", a.rc, errno, a.actual);
            return 2;
        }
        printf("ime-test: a100 cpu=%d %s (%d/16 mismatches)\n", a.actual, a.bad ? "FAIL" : "PASS",
               a.bad);
        return a.bad ? 1 : 0;
    }

    printf("usage: %s x100|a100\n", argv[0]);
    return 2;
}
