/*
   SPDX-License-Identifier: MIT

   apps/c/ime_conv3x3_a100.c — A100 IME2 8x16x8 的 3x3 int8 卷积

   与 X100 版同形状对拍：A100 每次处理 8 个输出列 x 8 个输出通道，
   K=16，9 个 tap 仍用普通 vmadot 累加。不依赖 slide。

   跑法：/bin/ime-conv3x3-a100
*/

#define _GNU_SOURCE

#include <fcntl.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define M_TILE 8
#define N_TILE 8

extern void ime_gemm_tile_a100(const int8_t *a, const int8_t *b, int32_t *c, size_t ktiles);

struct conv3x3 {
    int inch, outch;
    int in_h, in_w;
    int out_h, out_w;
    int stride_h, stride_w;
    int pad_h, pad_w;
    int kpad, ktiles, ktotal, mtiles;
    int8_t *wpack; /* [mtiles][ktotal][128] */
    int8_t *apack; /* [ktotal][128] */
    int32_t *c;    /* 8x8 */
};

static int mark_ai(void)
{
    int fd = open("/proc/set_ai_thread", O_WRONLY);
    if (fd < 0)
        return -1;
    int rc = write(fd, "1", 1);
    close(fd);
    return rc == 1 ? 0 : -1;
}

static int pin8(void)
{
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(8, &set);
    if (sched_setaffinity(0, sizeof(set), &set) != 0)
        return -1;
    usleep(20000);
    return 0;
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

static int conv_alloc(struct conv3x3 *g, int inch, int outch, int in_h, int in_w,
                      int stride, int pad)
{
    memset(g, 0, sizeof(*g));
    g->inch = inch;
    g->outch = outch;
    g->in_h = in_h;
    g->in_w = in_w;
    g->stride_h = g->stride_w = stride;
    g->pad_h = g->pad_w = pad;
    g->out_h = (in_h + 2 * pad - 3) / stride + 1;
    g->out_w = (in_w + 2 * pad - 3) / stride + 1;
    g->kpad = (inch + 15) & ~15;
    g->ktiles = g->kpad / 16;
    g->ktotal = 9 * g->ktiles;
    g->mtiles = outch / N_TILE;
    if (outch % N_TILE || g->out_h <= 0 || g->out_w <= 0)
        return -1;

    g->wpack = aligned_alloc(64, (size_t)g->mtiles * g->ktotal * 128);
    g->apack = aligned_alloc(64, (size_t)g->ktotal * 128);
    g->c = aligned_alloc(64, 64 * sizeof(int32_t));
    if (!g->wpack || !g->apack || !g->c)
        return -1;
    return 0;
}

static void conv_free(struct conv3x3 *g)
{
    free(g->wpack);
    free(g->apack);
    free(g->c);
}

static void pack_weight(struct conv3x3 *g, const int8_t *w)
{
    for (int it = 0; it < g->mtiles; it++)
        for (int tap = 0; tap < 9; tap++)
            for (int kt = 0; kt < g->ktiles; kt++) {
                int8_t *dst = g->wpack + ((it * g->ktotal + tap * g->ktiles + kt) * 128);
                for (int m = 0; m < 8; m++)
                    for (int k = 0; k < 16; k++) {
                        int c = kt * 16 + k;
                        int8_t v = 0;
                        if (c < g->inch)
                            v = w[((it * 8 + m) * g->inch + c) * 9 + tap];
                        dst[m * 16 + k] = v;
                    }
            }
}

static inline uint64_t ld64(const int8_t *p)
{
    uint64_t v;
    memcpy(&v, p, 8);
    return v;
}

static int8_t *prepack_input(const struct conv3x3 *g, const int8_t *x)
{
    int ph = g->in_h + 2 * g->pad_h;
    int pw = g->in_w + 2 * g->pad_w;
    int inN = g->in_h * g->in_w;
    int8_t *xp = aligned_alloc(64, (size_t)ph * pw * g->kpad);
    if (!xp)
        return NULL;
    memset(xp, 0, (size_t)ph * pw * g->kpad);

    for (int ih = 0; ih < g->in_h; ih++)
        for (int iw0 = 0; iw0 < g->in_w; iw0 += 8) {
            int n = g->in_w - iw0;
            if (n > 8)
                n = 8;
            for (int c0 = 0; c0 < g->kpad; c0 += 8) {
                uint64_t r[8];
                for (int c = 0; c < 8; c++) {
                    int cc = c0 + c;
                    if (cc < g->inch && n == 8) {
                        r[c] = ld64(x + (size_t)cc * inN + ih * g->in_w + iw0);
                    } else if (cc < g->inch) {
                        uint64_t v = 0;
                        const int8_t *src = x + (size_t)cc * inN + ih * g->in_w + iw0;
                        for (int j = 0; j < n; j++)
                            v |= (uint64_t)(uint8_t)src[j] << (8 * j);
                        r[c] = v;
                    } else {
                        r[c] = 0;
                    }
                }
                for (int j = 0; j < n; j++) {
                    uint64_t col = 0;
                    for (int c = 0; c < 8; c++)
                        col |= ((r[c] >> (8 * j)) & 0xff) << (8 * c);
                    memcpy(xp + ((size_t)(ih + g->pad_h) * pw + iw0 + j + g->pad_w) *
                                   g->kpad + c0,
                           &col, 8);
                }
            }
        }
    return xp;
}

static void pack_a(struct conv3x3 *g, const int8_t *xpad, int oh, int ow0)
{
    int pw = g->in_w + 2 * g->pad_w;

    for (int tap = 0; tap < 9; tap++) {
        int ky = tap / 3;
        int kx = tap % 3;
        int ph = oh * g->stride_h + ky;
        for (int kt = 0; kt < g->ktiles; kt++) {
            int8_t *dst = g->apack + ((tap * g->ktiles + kt) * 128);
            if (ow0 + 8 <= g->out_w) {
                for (int m = 0; m < 8; m++) {
                    const int8_t *src = xpad + ((size_t)ph * pw + (ow0 + m) * g->stride_w + kx) *
                                                  g->kpad + kt * 16;
                    memcpy(dst + m * 16, src, 16);
                }
            } else {
                for (int m = 0; m < 8; m++) {
                    int ow = ow0 + m;
                    if (ow >= g->out_w) {
                        memset(dst + m * 16, 0, 16);
                        continue;
                    }
                    int pcol = ow * g->stride_w + kx;
                    memcpy(dst + m * 16, xpad + ((size_t)ph * pw + pcol) * g->kpad + kt * 16, 16);
                }
            }
        }
    }
}

static void conv3x3_run(struct conv3x3 *g, const int8_t *xpad, int32_t *y)
{
    for (int oh = 0; oh < g->out_h; oh++)
        for (int ow0 = 0; ow0 < g->out_w; ow0 += M_TILE) {
            pack_a(g, xpad, oh, ow0);
            for (int it = 0; it < g->mtiles; it++) {
                const int8_t *b = g->wpack + (size_t)it * g->ktotal * 128;
                ime_gemm_tile_a100(g->apack, b, g->c, (size_t)g->ktotal);
                for (int m = 0; m < 8; m++) {
                    int ow = ow0 + m;
                    if (ow >= g->out_w)
                        break;
                    for (int n = 0; n < 8; n++)
                        y[(it * 8 + n) * g->out_h * g->out_w + oh * g->out_w + ow] =
                            g->c[m * 8 + n];
                }
            }
        }
}

static int conv_ref(const struct conv3x3 *g, const int8_t *x, const int8_t *w, int32_t *y)
{
    int inN = g->in_h * g->in_w;
    for (int oh = 0; oh < g->out_h; oh++)
        for (int ow = 0; ow < g->out_w; ow++)
            for (int o = 0; o < g->outch; o++) {
                int32_t sum = 0;
                for (int ky = 0; ky < 3; ky++)
                    for (int kx = 0; kx < 3; kx++) {
                        int ih = oh * g->stride_h - g->pad_h + ky;
                        int iw = ow * g->stride_w - g->pad_w + kx;
                        if ((unsigned)ih >= (unsigned)g->in_h || (unsigned)iw >= (unsigned)g->in_w)
                            continue;
                        for (int c = 0; c < g->inch; c++)
                            sum += (int32_t)w[(o * g->inch + c) * 9 + ky * 3 + kx] *
                                   (int32_t)x[c * inN + ih * g->in_w + iw];
                    }
                y[o * g->out_h * g->out_w + oh * g->out_w + ow] = sum;
            }
    return 0;
}

static int correct_test(void)
{
    struct conv3x3 g;
    int in_h = 9, in_w = 11, inch = 8, outch = 8;
    int8_t *x, *w;
    int32_t *y, *ref;
    int bad = 0;

    if (conv_alloc(&g, inch, outch, in_h, in_w, 1, 1) != 0)
        return -1;
    x = aligned_alloc(64, (size_t)inch * in_h * in_w);
    w = aligned_alloc(64, (size_t)outch * inch * 9);
    y = aligned_alloc(64, (size_t)outch * g.out_h * g.out_w * 4);
    ref = aligned_alloc(64, (size_t)outch * g.out_h * g.out_w * 4);
    if (!x || !w || !y || !ref)
        return -1;

    for (int i = 0; i < inch * in_h * in_w; i++)
        x[i] = (int8_t)(((i * 7 + 3) % 31) - 15);
    for (int i = 0; i < outch * inch * 9; i++)
        w[i] = (int8_t)(((i * 11 + 5) % 29) - 14);

    pack_weight(&g, w);
    int8_t *xpad = prepack_input(&g, x);
    conv3x3_run(&g, xpad, y);
    conv_ref(&g, x, w, ref);

    for (int i = 0; i < outch * g.out_h * g.out_w; i++) {
        if (y[i] != ref[i]) {
            if (bad < 4)
                printf("ime-conv3x3-a100: Y[%d] got %d want %d\n", i, y[i], ref[i]);
            bad++;
        }
    }
    printf("ime-conv3x3-a100: correctness %s (%d mismatches), out=%dx%dx%d\n",
           bad ? "FAIL" : "PASS", bad, outch, g.out_h, g.out_w);

    free(xpad);
    free(x);
    free(w);
    free(y);
    free(ref);
    conv_free(&g);
    return bad ? -1 : 0;
}

static void bench(void)
{
    struct conv3x3 g;
    int inch = 64, outch = 64, in_h = 64, in_w = 64;
    int8_t *x, *w;
    int32_t *y;
    double p0, p1, t0, t1;
    size_t macs;

    if (conv_alloc(&g, inch, outch, in_h, in_w, 1, 1) != 0) {
        printf("ime-conv3x3-a100: bench alloc failed\n");
        return;
    }
    x = aligned_alloc(64, (size_t)inch * in_h * in_w);
    w = aligned_alloc(64, (size_t)outch * inch * 9);
    y = aligned_alloc(64, (size_t)outch * g.out_h * g.out_w * 4);
    if (!x || !w || !y)
        return;
    for (int i = 0; i < inch * in_h * in_w; i++)
        x[i] = (int8_t)(((i * 7 + 3) % 31) - 15);
    for (int i = 0; i < outch * inch * 9; i++)
        w[i] = (int8_t)(((i * 11 + 5) % 29) - 14);
    pack_weight(&g, w);

    p0 = now_sec();
    int8_t *xpad = prepack_input(&g, x);
    p1 = now_sec();

    conv3x3_run(&g, xpad, y);
    t0 = now_sec();
    conv3x3_run(&g, xpad, y);
    t1 = now_sec();

    macs = (size_t)outch * inch * 9 * g.out_h * g.out_w;
    printf("ime-conv3x3-a100: bench %dx%dx%d -> %dx%dx%d, prepack=%.3f ms, conv=%.3f ms, %.2f GOPS\n",
           inch, in_h, in_w, outch, g.out_h, g.out_w, (p1 - p0) * 1000.0,
           (t1 - t0) * 1000.0, (double)macs / (t1 - t0) / 1e9);

    free(xpad);
    free(x);
    free(w);
    free(y);
    conv_free(&g);
}

int main(void)
{
    if (mark_ai() != 0 || pin8() != 0) {
        printf("ime-conv3x3-a100: mark/pin failed\n");
        return 1;
    }
    printf("ime-conv3x3-a100: cpu=%d\n", getcpu());
    if (correct_test() != 0)
        return 1;
    bench();
    return 0;
}
