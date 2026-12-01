/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   apps/c/ime_conv1x1.c — IME 1x1 卷积原型（X100，4x8x4）

   Y[M][N] = W[M][K] * X[K][N]
   M=outch, K=inch, N=H*W

   A tile = W[4][8]（行主序）
   B tile = X^T[4 空间][8 通道]（B^T 的几何布局）
   C tile = 4x4 int32

   两个优化：
     1. pack B 按 16 个空间 tile（64 个空间点）一块处理，让每个通道的
        cache line 被多个 tile 复用；
     2. 8 个 X100 worker 按输出通道 tile 切分，pack 只做一次。

   跑法：/bin/ime-conv1x1 [threads]
*/

#define _GNU_SOURCE

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define JT_BLOCK 64

extern void ime_gemm_tile_x100(const int8_t *a, const int8_t *b, int32_t *c, size_t ktiles);
extern void ime_vstart_zero(void);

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

struct conv1x1 {
    size_t M, N, K;
    size_t ktiles, mtiles, ntiles;
    int8_t *w, *x;
    int32_t *y;
    int8_t *a, *b;
    int32_t *c;
};

static int conv_alloc(struct conv1x1 *g, size_t M, size_t N, size_t K)
{
    g->M = M;
    g->N = N;
    g->K = K;
    g->ktiles = K / 8;
    g->mtiles = M / 4;
    g->ntiles = N / 4;
    if (K % 8 || M % 4 || N % 4)
        return -1;

    g->w = aligned_alloc(64, M * K);
    g->x = aligned_alloc(64, K * N);
    g->y = aligned_alloc(64, M * N * sizeof(int32_t));
    g->a = aligned_alloc(64, g->mtiles * g->ktiles * 32);
    g->b = aligned_alloc(64, g->ntiles * g->ktiles * 32);
    g->c = aligned_alloc(64, g->mtiles * g->ntiles * 16 * sizeof(int32_t));
    if (!g->w || !g->x || !g->y || !g->a || !g->b || !g->c)
        return -1;
    return 0;
}

static void conv_free(struct conv1x1 *g)
{
    free(g->w);
    free(g->x);
    free(g->y);
    free(g->a);
    free(g->b);
    free(g->c);
}

static void fill_data(struct conv1x1 *g)
{
    for (size_t i = 0; i < g->M * g->K; i++)
        g->w[i] = (int8_t)(((i * 7 + 3) % 31) - 15);
    for (size_t i = 0; i < g->K * g->N; i++)
        g->x[i] = (int8_t)(((i * 11 + 5) % 29) - 14);
    memset(g->y, 0, g->M * g->N * sizeof(int32_t));
}

static void pack_a(struct conv1x1 *g)
{
    for (size_t it = 0; it < g->mtiles; it++)
        for (size_t kt = 0; kt < g->ktiles; kt++) {
            int8_t *dst = g->a + (it * g->ktiles + kt) * 32;
            for (size_t m = 0; m < 4; m++)
                for (size_t k = 0; k < 8; k++)
                    dst[m * 8 + k] = g->w[(it * 4 + m) * g->K + kt * 8 + k];
        }
}

/*
   按 16 个空间 tile 一块处理：
     对每个 kt（8 个输入通道）和 jt block（64 个空间点），
     每个通道读 64 个连续字节（1 条 cache line），
     再散到 16 个 B tile。
*/
static void pack_b_range(struct conv1x1 *g, size_t jt0, size_t jt1)
{
    for (size_t kt = 0; kt < g->ktiles; kt++) {
        for (size_t jtb = jt0; jtb < jt1; jtb += JT_BLOCK) {
            size_t tcount = jt1 - jtb;
            if (tcount > JT_BLOCK)
                tcount = JT_BLOCK;

            for (size_t t = 0; t < tcount; t++) {
                uint64_t r0 = 0, r1 = 0, r2 = 0, r3 = 0;
                for (size_t k = 0; k < 8; k++) {
                    const int8_t *src = g->x + (kt * 8 + k) * g->N + jtb * 4 + t * 4;
                    uint32_t w;
                    memcpy(&w, src, 4);
                    r0 |= (uint64_t)(w & 0xff) << (8 * k);
                    r1 |= (uint64_t)((w >> 8) & 0xff) << (8 * k);
                    r2 |= (uint64_t)((w >> 16) & 0xff) << (8 * k);
                    r3 |= (uint64_t)((w >> 24) & 0xff) << (8 * k);
                }
                int8_t *dst = g->b + ((jtb + t) * g->ktiles + kt) * 32;
                uint64_t *d = (uint64_t *)dst;
                d[0] = r0;
                d[1] = r1;
                d[2] = r2;
                d[3] = r3;
            }
        }
    }
}

static void pack_b(struct conv1x1 *g)
{
    pack_b_range(g, 0, g->ntiles);
}

static void run_ime_jt_range(struct conv1x1 *g, size_t jt0, size_t jt1)
{
    ime_vstart_zero();
    for (size_t it = 0; it < g->mtiles; it++) {
        const int8_t *a = g->a + it * g->ktiles * 32;
        for (size_t jt = jt0; jt < jt1; jt++) {
            const int8_t *b = g->b + jt * g->ktiles * 32;
            int32_t *c = g->c + (it * g->ntiles + jt) * 16;
            ime_gemm_tile_x100(a, b, c, g->ktiles);
        }
    }
}

static void scatter(struct conv1x1 *g)
{
    for (size_t it = 0; it < g->mtiles; it++)
        for (size_t jt = 0; jt < g->ntiles; jt++) {
            const int32_t *c = g->c + (it * g->ntiles + jt) * 16;
            for (size_t m = 0; m < 4; m++)
                for (size_t n = 0; n < 4; n++)
                    g->y[(it * 4 + m) * g->N + jt * 4 + n] = c[m * 4 + n];
        }
}

static int correct_test(void)
{
    struct conv1x1 g;
    int bad = 0;

    memset(&g, 0, sizeof(g));
    if (conv_alloc(&g, 16, 64, 16) != 0) {
        printf("ime-conv1x1: alloc failed\n");
        return -1;
    }
    fill_data(&g);
    pack_a(&g);
    pack_b(&g);
    run_ime_jt_range(&g, 0, g.ntiles);
    scatter(&g);

    for (size_t m = 0; m < g.M; m++)
        for (size_t n = 0; n < g.N; n++) {
            int32_t ref = 0;
            for (size_t k = 0; k < g.K; k++)
                ref += (int32_t)g.w[m * g.K + k] * (int32_t)g.x[k * g.N + n];
            if (g.y[m * g.N + n] != ref) {
                if (bad < 4)
                    printf("ime-conv1x1: Y[%zu][%zu] got %d want %d\n", m, n,
                           g.y[m * g.N + n], ref);
                bad++;
            }
        }
    printf("ime-conv1x1: correctness %s (%d mismatches)\n", bad ? "FAIL" : "PASS", bad);
    conv_free(&g);
    return bad ? -1 : 0;
}

struct worker_arg {
    struct conv1x1 *g;
    size_t jt0, jt1;
    int cpu;
    int rc, actual;
    double sec, pack_sec;
    volatile int *ready, *go, *done;
};

static void *worker(void *p)
{
    struct worker_arg *w = (struct worker_arg *)p;

    w->rc = pin_cpu(w->cpu);
    w->actual = getcpu();
    if (w->rc != 0 || w->actual != w->cpu) {
        __sync_add_and_fetch(w->ready, 1);
        while (!*w->go)
            sched_yield();
        __sync_add_and_fetch(w->done, 1);
        return NULL;
    }

    double p0 = now_sec();
    pack_b_range(w->g, w->jt0, w->jt1);
    w->pack_sec = now_sec() - p0;

    __sync_add_and_fetch(w->ready, 1);
    while (!*w->go)
        sched_yield();

    double t0 = now_sec();
    run_ime_jt_range(w->g, w->jt0, w->jt1);
    double t1 = now_sec();
    __sync_add_and_fetch(w->done, 1);
    w->sec = t1 - t0;
    return NULL;
}

static void bench(int threads)
{
    struct conv1x1 g;
    double pack_sec = 0, pack_max = 0, wall = 0;
    size_t macs;
    int ok = 0;
    volatile int ready = 0, go = 0, done = 0;

    memset(&g, 0, sizeof(g));
    if (conv_alloc(&g, 64, 4096, 64) != 0) {
        printf("ime-conv1x1: bench alloc failed\n");
        return;
    }
    fill_data(&g);
    macs = g.M * g.N * g.K;

    if (threads <= 1) {
        if (pin_cpu(0) != 0) {
            printf("ime-conv1x1: pin cpu0 failed\n");
            conv_free(&g);
            return;
        }
        double t0 = now_sec();
        pack_a(&g);
        pack_b(&g);
        double t1 = now_sec();
        pack_sec = t1 - t0;

        run_ime_jt_range(&g, 0, g.ntiles);
        t0 = now_sec();
        run_ime_jt_range(&g, 0, g.ntiles);
        t1 = now_sec();
        wall = t1 - t0;
        ok = 1;
        printf("ime-conv1x1: kernel threads=1 wall=%.3f ms total %.2f GOPS\n", wall * 1000.0,
               (double)macs / wall / 1e9);
    } else {
        if (threads > 8)
            threads = 8;
        if (pin_cpu(0) != 0) {
            printf("ime-conv1x1: pin cpu0 failed\n");
            conv_free(&g);
            return;
        }
        pack_a(&g);

        struct worker_arg args[8];
        pthread_t th[8];
        int created = 0;
        size_t per = (g.ntiles + threads - 1) / threads;
        size_t main_jt1 = per > g.ntiles ? g.ntiles : per;

        memset(args, 0, sizeof(args));
        for (int i = 1; i < threads; i++) {
            size_t jt0 = (size_t)i * per;
            size_t jt1 = jt0 + per;
            if (jt1 > g.ntiles)
                jt1 = g.ntiles;
            if (jt0 >= g.ntiles)
                break;
            args[i].g = &g;
            args[i].jt0 = jt0;
            args[i].jt1 = jt1;
            args[i].cpu = i;
            args[i].ready = &ready;
            args[i].go = &go;
            args[i].done = &done;
            if (pthread_create(&th[i], NULL, worker, &args[i]) != 0)
                break;
            pthread_detach(th[i]);
            created++;
        }

        double p0 = now_sec();
        pack_b_range(&g, 0, main_jt1);
        pack_sec = now_sec() - p0;
        pack_max = pack_sec;

        while (ready < created)
            sched_yield();
        double t0 = now_sec();
        go = 1;
        run_ime_jt_range(&g, 0, main_jt1);
        double main_sec = now_sec() - t0;
        while (done < created)
            sched_yield();
        double t1 = now_sec();
        wall = t1 - t0;

        ok = 1;
        printf("ime-conv1x1: worker0 cpu=0 jt[0,%zu) pack=%.3f ms kernel=%.3f ms\n", main_jt1,
               pack_sec * 1000.0, main_sec * 1000.0);
        for (int i = 1; i <= created; i++) {
            if (args[i].pack_sec > pack_max)
                pack_max = args[i].pack_sec;
            if (args[i].rc != 0 || args[i].actual != args[i].cpu) {
                printf("ime-conv1x1: worker%d pin failed rc=%d actual=%d\n", i, args[i].rc,
                       args[i].actual);
                continue;
            }
            ok++;
            printf("ime-conv1x1: worker%d cpu=%d jt[%zu,%zu) pack=%.3f ms kernel=%.3f ms\n", i,
                   args[i].actual, args[i].jt0, args[i].jt1, args[i].pack_sec * 1000.0,
                   args[i].sec * 1000.0);
        }
        printf("ime-conv1x1: kernel threads=%d wall=%.3f ms total %.2f GOPS\n", ok,
               wall * 1000.0, (double)macs * ok / threads / wall / 1e9);
    }

    if (threads > 1)
        pack_sec = pack_max;
    printf("ime-conv1x1: M=%zu N=%zu K=%zu\n", g.M, g.N, g.K);
    printf("ime-conv1x1: pack %.3f ms  (A+B %.1f KiB, %.1f GB/s)\n", pack_sec * 1000.0,
           (double)(g.mtiles * g.ktiles * 32 + g.ntiles * g.ktiles * 32) / 1024.0,
           (double)(g.mtiles * g.ktiles * 32 + g.ntiles * g.ktiles * 32) / pack_sec / 1e9);
    if (ok > 0 && wall > 0) {
        printf("ime-conv1x1: kernel %.3f ms  %.2f GOPS\n", wall * 1000.0,
               (double)macs * ok / (threads > 1 ? threads : 1) / wall / 1e9);
        printf("ime-conv1x1: layer estimate pack+kernel = %.3f ms\n", (pack_sec + wall) * 1000.0);
    }
    /* 不返回 libc/pthread 清理：当前内核的线程退出栈复用路径在
     * 多次 8 线程 join 后会 pc=0 SIGSEGV，这里直接 exit_group。
     * 这是临时规避，内核 pthread 退出路径另修。 */
    _exit(0);
}

int main(int argc, char **argv)
{
    int threads = argc > 1 ? atoi(argv[1]) : 1;

    if (geteuid() != 0) {
        printf("ime-conv1x1: must run as root\n");
        return 1;
    }
    if (pin_cpu(0) != 0) {
        printf("ime-conv1x1: pin cpu0 before correctness failed\n");
        return 1;
    }
    printf("ime-conv1x1: correctness cpu=%d\n", getcpu());
    if (correct_test() != 0)
        return 1;
    bench(threads);
    return 0;
}
