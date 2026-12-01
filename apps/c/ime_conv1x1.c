/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   apps/c/ime_conv1x1.c — IME 1x1 卷积原型（X100，4x8x4）

   把 1x1 conv 看成 GEMM：
     Y[M][N] = W[M][K] * X[K][N]
     M = outch, K = inch, N = H*W

   映射到 IME：
     A tile = W[4 输出通道][8 输入通道]       （行主序）
     B tile = X 的转置块 [4 个空间点][8 输入通道]（B^T 的几何布局）
     C tile = 4x4 int32

   本程序做两件事：
     1. 小尺寸正确性：W/X int8 -> IME -> int32，和标量参考逐元素对拍；
     2. 大尺寸性能：真实 1x1 conv 布局的 pack + IME GEMM，测 pack 带宽和
        kernel GOPS。

   这是 ncnn `ConvolutionIME` 之前的 kernel/layout 验证，不是完整层。

   跑法：/bin/ime-conv1x1
*/

#define _GNU_SOURCE

#include <errno.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

extern void ime_gemm_tile_x100(const int8_t *a, const int8_t *b, int32_t *c, size_t ktiles);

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

static double now_sec(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

struct conv1x1 {
    size_t M, N, K;    /* outch, spatial, inch */
    size_t ktiles;     /* K / 8 */
    size_t mtiles;     /* M / 4 */
    size_t ntiles;     /* N / 4 */
    int8_t *w;         /* M*K */
    int8_t *x;         /* K*N */
    int32_t *y;        /* M*N */
    int8_t *a;         /* mtiles*ktiles*32 */
    int8_t *b;         /* ntiles*ktiles*32 */
    int32_t *c;        /* mtiles*ntiles*16 */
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
    for (size_t it = 0; it < g->mtiles; it++) {
        for (size_t kt = 0; kt < g->ktiles; kt++) {
            int8_t *dst = g->a + (it * g->ktiles + kt) * 32;
            for (size_t m = 0; m < 4; m++)
                for (size_t k = 0; k < 8; k++)
                    dst[m * 8 + k] = g->w[(it * 4 + m) * g->K + kt * 8 + k];
        }
    }
}

static void pack_b(struct conv1x1 *g)
{
    for (size_t jt = 0; jt < g->ntiles; jt++) {
        for (size_t kt = 0; kt < g->ktiles; kt++) {
            int8_t *dst = g->b + (jt * g->ktiles + kt) * 32;
            for (size_t n = 0; n < 4; n++)
                for (size_t k = 0; k < 8; k++)
                    dst[n * 8 + k] = g->x[(kt * 8 + k) * g->N + jt * 4 + n];
        }
    }
}

static void run_ime(struct conv1x1 *g)
{
    for (size_t it = 0; it < g->mtiles; it++) {
        const int8_t *a = g->a + it * g->ktiles * 32;
        for (size_t jt = 0; jt < g->ntiles; jt++) {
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
    run_ime(&g);
    scatter(&g);

    for (size_t m = 0; m < g.M; m++) {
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
    }
    printf("ime-conv1x1: correctness %s (%d mismatches)\n", bad ? "FAIL" : "PASS", bad);
    conv_free(&g);
    return bad ? -1 : 0;
}

static void bench(void)
{
    struct conv1x1 g;
    double t0, t1, pack_sec, kern_sec;
    size_t macs;

    memset(&g, 0, sizeof(g));
    if (conv_alloc(&g, 64, 4096, 64) != 0) {
        printf("ime-conv1x1: bench alloc failed\n");
        return;
    }
    fill_data(&g);

    t0 = now_sec();
    pack_a(&g);
    pack_b(&g);
    t1 = now_sec();
    pack_sec = t1 - t0;

    run_ime(&g); /* warmup */

    t0 = now_sec();
    run_ime(&g);
    t1 = now_sec();
    kern_sec = t1 - t0;

    macs = g.M * g.N * g.K;
    printf("ime-conv1x1: M=%zu N=%zu K=%zu\n", g.M, g.N, g.K);
    printf("ime-conv1x1: pack %.3f ms  (A+B %.1f KiB, %.1f GB/s)\n", pack_sec * 1000.0,
           (double)(g.mtiles * g.ktiles * 32 + g.ntiles * g.ktiles * 32) / 1024.0,
           (double)(g.mtiles * g.ktiles * 32 + g.ntiles * g.ktiles * 32) / pack_sec / 1e9);
    printf("ime-conv1x1: kernel %.3f ms  %.2f GOPS\n", kern_sec * 1000.0,
           (double)macs / kern_sec / 1e9);
    conv_free(&g);
}

int main(void)
{
    if (geteuid() != 0) {
        printf("ime-conv1x1: must run as root\n");
        return 1;
    }
    if (pin_cpu(0) != 0) {
        printf("ime-conv1x1: pin cpu0 failed\n");
        return 1;
    }
    if (correct_test() != 0)
        return 1;
    bench();
    return 0;
}
