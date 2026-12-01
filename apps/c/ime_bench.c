/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   apps/c/ime_bench.c — IME tile loop 吞吐基准

   每个 tile：
     X100: 4x8x4, 128 MAC, A/B 32B, C 64B
     A100: 8x16x8, 1024 MAC, A/B 128B, C 256B

   测的是“预打包好的 tile 连续处理”的 kernel 吞吐（含 load/store），
   不包含 packing。先看单核/8 核 GOPS，再决定是否加 TCM staging。

   跑法：
     ime-bench x100 1
     ime-bench x100 8
     ime-bench a100 1
     ime-bench a100 8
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

extern void ime_tile_loop_x100(const int8_t *a, const int8_t *b, int32_t *c, size_t ntiles);
extern void ime_tile_loop_a100(const int8_t *a, const int8_t *b, int32_t *c, size_t ntiles);

#define TILE_MACS_X100 128ULL
#define TILE_MACS_A100 1024ULL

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

struct bench_arg {
    int a100;
    int cpu;
    size_t ntiles;
    int rc;
    int actual;
    double sec;
    uint64_t checksum;
    int8_t *ab_a;
    int8_t *ab_b;
    int32_t *c;
    volatile int *ready;
    volatile int *go;
    volatile int *done;
};

static void *bench_worker(void *p)
{
    struct bench_arg *a = (struct bench_arg *)p;
    size_t ab_size = a->ntiles * (a->a100 ? 128U : 32U);
    size_t c_size = a->ntiles * (a->a100 ? 256U : 64U);
    int8_t *ab_a = a->ab_a;
    int8_t *ab_b = a->ab_b;
    int32_t *c = a->c;
    double t0, t1;

    a->rc = pin_cpu(a->cpu);
    a->actual = getcpu();
    if (a->rc != 0 || a->actual != a->cpu) {
        __sync_add_and_fetch(a->ready, 1);
        while (!*a->go)
            sched_yield();
        __sync_add_and_fetch(a->done, 1);
        return NULL;
    }

    for (size_t i = 0; i < ab_size; i++) {
        ab_a[i] = (int8_t)((i * 7 + 3) & 0x3f);
        ab_b[i] = (int8_t)((i * 11 + 5) & 0x3f);
    }
    memset(c, 0, c_size);

    if (a->a100)
        ime_tile_loop_a100(ab_a, ab_b, c, a->ntiles);
    else
        ime_tile_loop_x100(ab_a, ab_b, c, a->ntiles);

    __sync_add_and_fetch(a->ready, 1);
    while (!*a->go)
        sched_yield();

    t0 = now_sec();
    if (a->a100)
        ime_tile_loop_a100(ab_a, ab_b, c, a->ntiles);
    else
        ime_tile_loop_x100(ab_a, ab_b, c, a->ntiles);
    t1 = now_sec();
    __sync_add_and_fetch(a->done, 1);

    a->sec = t1 - t0;
    a->checksum = 0;
    for (size_t i = 0; i < c_size / sizeof(int32_t); i += 1024)
        a->checksum += (uint64_t)(uint32_t)c[i];

    return NULL;
}

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "x100";
    int threads = argc > 2 ? atoi(argv[2]) : 1;
    int a100;
    size_t ntiles;
    struct bench_arg args[16];
    pthread_t th[16];
    int created = 0;
    int ok = 0;
    double wall = 0;
    uint64_t checksum = 0;
    volatile int ready = 0;
    volatile int go = 0;
    volatile int done = 0;

    if (geteuid() != 0) {
        printf("ime-bench: must run as root\n");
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

    ntiles = a100 ? 131072U : 262144U;
    if (a100 && mark_ai() != 0) {
        printf("ime-bench: mark AI failed\n");
        return 2;
    }

    memset(args, 0, sizeof(args));
    for (int i = 0; i < threads; i++) {
        size_t ab_size = ntiles * (a100 ? 128U : 32U);
        size_t c_size = ntiles * (a100 ? 256U : 64U);
        args[i].a100 = a100;
        args[i].cpu = (a100 ? 8 : 0) + i;
        args[i].ntiles = ntiles;
        args[i].ab_a = aligned_alloc(64, ab_size);
        args[i].ab_b = aligned_alloc(64, ab_size);
        args[i].c = aligned_alloc(64, c_size);
        args[i].ready = &ready;
        args[i].go = &go;
        args[i].done = &done;
        if (!args[i].ab_a || !args[i].ab_b || !args[i].c) {
            printf("ime-bench: alloc thread%d failed\n", i);
            threads = i;
            break;
        }
    }

    for (int i = 0; i < threads; i++) {
        if (pthread_create(&th[i], NULL, bench_worker, &args[i]) != 0) {
            printf("ime-bench: pthread_create %d failed: %s\n", i, strerror(errno));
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
            printf("ime-bench: worker%d pin failed rc=%d actual=%d\n", i, args[i].rc, args[i].actual);
            continue;
        }
        ok++;
        checksum += args[i].checksum;
        printf("ime-bench: %s worker%d cpu=%d ntiles=%zu %.3f ms  %.2f GOPS\n", mode, i,
               args[i].actual, args[i].ntiles, args[i].sec * 1000.0,
               (double)args[i].ntiles * (a100 ? TILE_MACS_A100 : TILE_MACS_X100) / args[i].sec /
                   1e9);
    }

    for (int i = 0; i < threads; i++) {
        free(args[i].ab_a);
        free(args[i].ab_b);
        free(args[i].c);
    }

    if (ok > 0 && wall > 0) {
        double total = (double)ntiles * ok * (a100 ? TILE_MACS_A100 : TILE_MACS_X100);
        printf("ime-bench: %s threads=%d wall=%.3f ms total %.2f GOPS  checksum=0x%llx\n", mode,
               ok, wall * 1000.0, total / wall / 1e9, (unsigned long long)checksum);
    }
    return ok > 0 ? 0 : 2;
}
