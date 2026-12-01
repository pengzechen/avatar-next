/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   apps/c/ime_gemm.c — IME GEMM 基准（K 累加，C 只写一次）

   和 ime-bench 的 tile streaming 不同：
     - 每个输出 tile 只清一次累加器；
     - 沿 K 循环 ktiles 个 tile，每个做一次 vmadot；
     - 最后只把 C 写回一次。
   这更接近真实卷积/GEMM 的 K 复用，不会用 C 的写带宽把 DRAM 打满。

   固定 M=N=K=512：
     X100: tile 4x8x4, 128x128 输出 tile, ktiles=64
     A100: tile 8x16x8, 64x64 输出 tile, ktiles=32
   两者 A/B 各 256 KiB，C 1 MiB，每线程约 1.5 MiB。

   跑法：
     ime-gemm x100 1
     ime-gemm x100 8
     ime-gemm a100 1
     ime-gemm a100 8
*/

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define GEMM_M 512
#define GEMM_N 512
#define GEMM_K 512

extern void ime_gemm_tile_x100(const int8_t *a, const int8_t *b, int32_t *c, size_t ktiles);
extern void ime_gemm_tile_a100(const int8_t *a, const int8_t *b, int32_t *c, size_t ktiles);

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

static double now_sec(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

struct gemm_arg {
    int a100;
    int cpu;
    int8_t *a;
    int8_t *b;
    int32_t *c;
    size_t a_bytes;
    size_t b_bytes;
    size_t c_bytes;
    size_t ktiles;
    size_t mtiles;
    size_t ntiles;
    int rc;
    int actual;
    double sec;
    uint64_t checksum;
    volatile int *ready;
    volatile int *go;
    volatile int *done;
};

static void run_gemm(struct gemm_arg *g)
{
    size_t ab_tile = g->a100 ? 128U : 32U;
    size_t c_tile = g->a100 ? 256U : 64U;

    for (size_t i = 0; i < g->mtiles; i++) {
        const int8_t *a = g->a + i * g->ktiles * ab_tile;
        for (size_t j = 0; j < g->ntiles; j++) {
            const int8_t *b = g->b + j * g->ktiles * ab_tile;
            int32_t *c = (int32_t *)((int8_t *)g->c + (i * g->ntiles + j) * c_tile);
            if (g->a100)
                ime_gemm_tile_a100(a, b, c, g->ktiles);
            else
                ime_gemm_tile_x100(a, b, c, g->ktiles);
        }
    }
}

static void *gemm_worker(void *p)
{
    struct gemm_arg *g = (struct gemm_arg *)p;

    g->rc = pin_cpu(g->cpu);
    g->actual = getcpu();
    if (g->rc != 0 || g->actual != g->cpu) {
        __sync_add_and_fetch(g->ready, 1);
        while (!*g->go)
            sched_yield();
        __sync_add_and_fetch(g->done, 1);
        return NULL;
    }

    for (size_t i = 0; i < g->a_bytes; i++) {
        g->a[i] = (int8_t)((i * 7 + 3) & 0x3f);
        g->b[i] = (int8_t)((i * 11 + 5) & 0x3f);
    }
    memset(g->c, 0, g->c_bytes);

    run_gemm(g); /* warmup */

    __sync_add_and_fetch(g->ready, 1);
    while (!*g->go)
        sched_yield();

    double t0 = now_sec();
    run_gemm(g);
    double t1 = now_sec();
    __sync_add_and_fetch(g->done, 1);

    g->sec = t1 - t0;
    g->checksum = 0;
    for (size_t i = 0; i < g->c_bytes / sizeof(int32_t); i += 1024)
        g->checksum += (uint64_t)(uint32_t)g->c[i];
    return NULL;
}

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "x100";
    int threads = argc > 2 ? atoi(argv[2]) : 1;
    int a100;
    size_t tile, mtiles, ntiles, ktiles, ab_tile, c_tile;
    size_t a_bytes, b_bytes, c_bytes;
    struct gemm_arg args[16];
    pthread_t th[16];
    int created = 0;
    int ok = 0;
    double wall = 0;
    uint64_t checksum = 0;
    volatile int ready = 0;
    volatile int go = 0;
    volatile int done = 0;

    if (geteuid() != 0) {
        printf("ime-gemm: must run as root\n");
        return 1;
    }
    if (strcmp(mode, "x100") == 0)
        a100 = 0;
    else if (strcmp(mode, "a100") == 0)
        a100 = 1;
    else {
        printf("usage: %s x100|a100 [threads]\n", argv[0]);
        return 2;
    }

    if (threads < 1)
        threads = 1;
    if (threads > 8)
        threads = 8;

    tile = a100 ? 8 : 4;
    mtiles = GEMM_M / tile;
    ntiles = GEMM_N / tile;
    ktiles = GEMM_K / (a100 ? 16 : 8);
    ab_tile = a100 ? 128 : 32;
    c_tile = a100 ? 256 : 64;
    a_bytes = mtiles * ktiles * ab_tile;
    b_bytes = ntiles * ktiles * ab_tile;
    c_bytes = mtiles * ntiles * c_tile;

    if (a100 && mark_ai() != 0) {
        printf("ime-gemm: mark AI failed\n");
        return 2;
    }

    memset(args, 0, sizeof(args));
    for (int i = 0; i < threads; i++) {
        args[i].a100 = a100;
        args[i].cpu = (a100 ? 8 : 0) + i;
        args[i].a_bytes = a_bytes;
        args[i].b_bytes = b_bytes;
        args[i].c_bytes = c_bytes;
        args[i].ktiles = ktiles;
        args[i].mtiles = mtiles;
        args[i].ntiles = ntiles;
        args[i].a = aligned_alloc(64, a_bytes);
        args[i].b = aligned_alloc(64, b_bytes);
        args[i].c = aligned_alloc(64, c_bytes);
        args[i].ready = &ready;
        args[i].go = &go;
        args[i].done = &done;
        if (!args[i].a || !args[i].b || !args[i].c) {
            printf("ime-gemm: alloc thread%d failed\n", i);
            threads = i;
            break;
        }
    }

    for (int i = 0; i < threads; i++) {
        if (pthread_create(&th[i], NULL, gemm_worker, &args[i]) != 0) {
            printf("ime-gemm: pthread_create %d failed: %s\n", i, strerror(errno));
            break;
        }
        created++;
    }

    while (ready < created)
        sched_yield();
    double t_start = now_sec();
    go = 1;
    while (done < created)
        sched_yield();
    double t_end = now_sec();
    wall = t_end - t_start;

    for (int i = 0; i < created; i++)
        pthread_join(th[i], NULL);

    for (int i = 0; i < created; i++) {
        if (args[i].rc != 0 || args[i].actual != args[i].cpu) {
            printf("ime-gemm: worker%d pin failed rc=%d actual=%d\n", i, args[i].rc, args[i].actual);
            continue;
        }
        ok++;
        checksum += args[i].checksum;
        printf("ime-gemm: %s worker%d cpu=%d %.3f ms  %.2f GOPS\n", mode, i, args[i].actual,
               args[i].sec * 1000.0, (double)GEMM_M * GEMM_N * GEMM_K / args[i].sec / 1e9);
    }

    for (int i = 0; i < threads; i++) {
        free(args[i].a);
        free(args[i].b);
        free(args[i].c);
    }

    if (ok > 0 && wall > 0) {
        double total = (double)GEMM_M * GEMM_N * GEMM_K * ok;
        printf("ime-gemm: %s threads=%d wall=%.3f ms total %.2f GOPS  checksum=0x%llx\n", mode,
               ok, wall * 1000.0, total / wall / 1e9, (unsigned long long)checksum);
    }
    return ok > 0 ? 0 : 2;
}
