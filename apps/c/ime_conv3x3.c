/*
   SPDX-License-Identifier: MIT

   apps/c/ime_conv3x3.c — 通用 3x3 int8 卷积算子（X100 IME 4x8x4）

   Y[O][OH][OW] = sum_{ky,kx,C} W[O][C][ky][kx] * X[C][ih][iw]

   做法：每个输出空间 block（4 个输出列）把 9 个 tap 的 A tile
   全部拼进一个 K=9*inch 的 GEMM，再用标准 vmadot 一次累加。
   - A 只在该 block 内存在，不生成整层 im2col；
   - B 权重按 [outch block][tap][channel group] 预打包；
   - 支持 stride 1/2、pad 0/1，尾部输出列自动补零。

   这是“算子”，不是 YOLO 专用层；后续可加 bias/activation/量化参数。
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

#define M_TILE 4

extern void ime_gemm_tile_x100(const int8_t *a, const int8_t *b, int32_t *c, size_t ktiles);

struct conv3x3 {
    int inch, outch;
    int in_h, in_w;
    int out_h, out_w;
    int stride_h, stride_w;
    int pad_h, pad_w;
    int kpad;        /* inch rounded up to 8 */
    int ktiles;
    int ktotal;      /* 9 * ktiles */
    int mtiles;      /* outch / 4 */
    int8_t *wpack;       /* [mtiles][ktotal][32] */
    int8_t *apack[8];    /* per-worker [ktotal][32] */
    int32_t *c[8];       /* per-worker [M_TILE][4] */
};

static int pin_cpu(int cpu)
{
    cpu_set_t set;

    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    if (sched_setaffinity(0, sizeof(set), &set) != 0)
        return -1;
    usleep(20000);
    return 0;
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
    g->kpad = (inch + 7) & ~7;
    g->ktiles = g->kpad / 8;
    g->ktotal = 9 * g->ktiles;
    g->mtiles = outch / 4;
    if (outch % 4 || g->out_h <= 0 || g->out_w <= 0)
        return -1;

    g->wpack = aligned_alloc(64, (size_t)g->mtiles * g->ktotal * 32);
    if (!g->wpack)
        return -1;
    for (int i = 0; i < 8; i++) {
        g->apack[i] = aligned_alloc(64, (size_t)g->ktotal * 32);
        g->c[i] = aligned_alloc(64, M_TILE * 4 * sizeof(int32_t));
        if (!g->apack[i] || !g->c[i])
            return -1;
    }
    return 0;
}

static void conv_free(struct conv3x3 *g)
{
    free(g->wpack);
    for (int i = 0; i < 8; i++) {
        free(g->apack[i]);
        free(g->c[i]);
    }
}

/* W[outch][inch][3][3] -> [mtiles][tap][kt][4][8] */
static void pack_weight(struct conv3x3 *g, const int8_t *w)
{
    for (int it = 0; it < g->mtiles; it++) {
        for (int tap = 0; tap < 9; tap++) {
            for (int kt = 0; kt < g->ktiles; kt++) {
                int8_t *dst = g->wpack + ((it * g->ktotal + tap * g->ktiles + kt) * 32);
                for (int m = 0; m < 4; m++) {
                    for (int k = 0; k < 8; k++) {
                        int c = kt * 8 + k;
                        int8_t v = 0;
                        if (c < g->inch)
                            v = w[((it * 4 + m) * g->inch + c) * 9 + tap];
                        dst[m * 8 + k] = v;
                    }
                }
            }
        }
    }
}

/*
   输入先转成带 pad 的 NHWC：xpad[ph][pw][kpad]。
   之后每个 tap/kt 的 A tile 只是 4 次 8 字节拷贝，不再逐字节 gather。
*/
static inline uint64_t ld64(const int8_t *p)
{
    uint64_t v;
    memcpy(&v, p, 8);
    return v;
}

static inline void st64(int8_t *p, uint64_t v)
{
    memcpy(p, &v, 8);
}

/*
   NCHW -> padded NHWC，按 8 个通道 x 8 个空间点做 8x8 字节转置。
   这是 transpose，不是逐通道 gather；输入每通道读 8 字节连续。
*/
static void prepack_rows(const struct conv3x3 *g, const int8_t *x, int8_t *xp, int ih0,
                         int ih1)
{
    int ph = g->in_h + 2 * g->pad_h;
    int pw = g->in_w + 2 * g->pad_w;
    int inN = g->in_h * g->in_w;

    for (int ih = ih0; ih < ih1; ih++) {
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
                    st64(xp + ((size_t)(ih + g->pad_h) * pw + iw0 + j + g->pad_w) *
                                  g->kpad + c0,
                         col);
                }
            }
        }
    }
}

static int8_t *prepack_alloc(const struct conv3x3 *g)
{
    int ph = g->in_h + 2 * g->pad_h;
    int pw = g->in_w + 2 * g->pad_w;
    int8_t *xp = aligned_alloc(64, (size_t)ph * pw * g->kpad);
    if (!xp)
        return NULL;
    memset(xp, 0, (size_t)ph * pw * g->kpad);
    return xp;
}

static int8_t *prepack_input(const struct conv3x3 *g, const int8_t *x)
{
    int8_t *xp = prepack_alloc(g);
    if (!xp)
        return NULL;
    prepack_rows(g, x, xp, 0, g->in_h);
    return xp;
}

static void pack_a(struct conv3x3 *g, const int8_t *xpad, int oh, int ow0, int tid)
{
    int pw = g->in_w + 2 * g->pad_w;

    for (int tap = 0; tap < 9; tap++) {
        int ky = tap / 3;
        int kx = tap % 3;
        int ph = oh * g->stride_h + ky;
        for (int kt = 0; kt < g->ktiles; kt++) {
            int8_t *dst = g->apack[tid] + ((tap * g->ktiles + kt) * 32);
            if (ow0 + 4 <= g->out_w) {
                const int8_t *base =
                    xpad + ((size_t)ph * pw + ow0 * g->stride_w + kx) * g->kpad + kt * 8;
                uint64_t *d = (uint64_t *)dst;
                d[0] = ld64(base);
                d[1] = ld64(base + (size_t)g->stride_w * g->kpad);
                d[2] = ld64(base + (size_t)2 * g->stride_w * g->kpad);
                d[3] = ld64(base + (size_t)3 * g->stride_w * g->kpad);
            } else {
                for (int m = 0; m < 4; m++) {
                    int ow = ow0 + m;
                    if (ow >= g->out_w) {
                        memset(dst + m * 8, 0, 8);
                        continue;
                    }
                    int pcol = ow * g->stride_w + kx;
                    memcpy(dst + m * 8,
                           xpad + ((size_t)ph * pw + pcol) * g->kpad + kt * 8, 8);
                }
            }
        }
    }
}

static void conv3x3_run(struct conv3x3 *g, const int8_t *xpad, int32_t *y, int tid,
                        int oh0, int oh1)
{
    for (int oh = oh0; oh < oh1; oh++) {
        for (int ow0 = 0; ow0 < g->out_w; ow0 += M_TILE) {
            pack_a(g, xpad, oh, ow0, tid);

            for (int it = 0; it < g->mtiles; it++) {
                const int8_t *b = g->wpack + (size_t)it * g->ktotal * 32;
                ime_gemm_tile_x100(g->apack[tid], b, g->c[tid], (size_t)g->ktotal);

                for (int m = 0; m < 4; m++) {
                    int ow = ow0 + m;
                    if (ow >= g->out_w)
                        break;
                    for (int n = 0; n < 4; n++)
                        y[(it * 4 + n) * g->out_h * g->out_w + oh * g->out_w + ow] =
                            g->c[tid][m * 4 + n];
                }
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

    if (conv_alloc(&g, inch, outch, in_h, in_w, 1, 1) != 0) {
        printf("ime-conv3x3: alloc failed\n");
        return -1;
    }
    x = aligned_alloc(64, (size_t)inch * in_h * in_w);
    w = aligned_alloc(64, (size_t)outch * inch * 9);
    y = aligned_alloc(64, (size_t)outch * g.out_h * g.out_w * 4);
    ref = aligned_alloc(64, (size_t)outch * g.out_h * g.out_w * 4);
    if (!x || !w || !y || !ref) {
        printf("ime-conv3x3: buf alloc failed\n");
        return -1;
    }

    for (int i = 0; i < inch * in_h * in_w; i++)
        x[i] = (int8_t)(((i * 7 + 3) % 31) - 15);
    for (int i = 0; i < outch * inch * 9; i++)
        w[i] = (int8_t)(((i * 11 + 5) % 29) - 14);

    pack_weight(&g, w);
    int8_t *xpad = prepack_input(&g, x);
    if (!xpad) {
        printf("ime-conv3x3: prepack failed\n");
        return -1;
    }
    conv3x3_run(&g, xpad, y, 0, 0, g.out_h);
    conv_ref(&g, x, w, ref);
    free(xpad);

    for (int i = 0; i < outch * g.out_h * g.out_w; i++) {
        if (y[i] != ref[i]) {
            if (bad < 4)
                printf("ime-conv3x3: Y[%d] got %d want %d\n", i, y[i], ref[i]);
            bad++;
        }
    }
    printf("ime-conv3x3: correctness %s (%d mismatches), out=%dx%dx%d\n",
           bad ? "FAIL" : "PASS", bad, outch, g.out_h, g.out_w);

    free(x);
    free(w);
    free(y);
    free(ref);
    conv_free(&g);
    return bad ? -1 : 0;
}

static int getcpu(void)
{
    unsigned cpu = 0;
    if (syscall(SYS_getcpu, &cpu, NULL, NULL) != 0)
        return -1;
    return (int)cpu;
}

struct worker_arg {
    struct conv3x3 *g;
    const int8_t *x;
    const int8_t *xpad;
    int32_t *y;
    int tid, ih0, ih1, oh0, oh1, cpu;
    int rc, actual;
    double sec, prepack_sec;
    volatile int *ready, *go, *done;
};

static void *worker(void *p)
{
    struct worker_arg *w = (struct worker_arg *)p;

    w->rc = pin_cpu(w->cpu);
    w->actual = getcpu();

    double q0 = now_sec();
    prepack_rows(w->g, w->x, (int8_t *)w->xpad, w->ih0, w->ih1);
    w->prepack_sec = now_sec() - q0;

    __sync_add_and_fetch(w->ready, 1);
    while (!*w->go)
        sched_yield();

    if (w->rc != 0 || w->actual != w->cpu) {
        __sync_add_and_fetch(w->done, 1);
        return NULL;
    }

    double t0 = now_sec();
    conv3x3_run(w->g, w->xpad, w->y, w->tid, w->oh0, w->oh1);
    double t1 = now_sec();
    w->sec = t1 - t0;
    __sync_add_and_fetch(w->done, 1);
    return NULL;
}

static void bench(int threads)
{
    struct conv3x3 g;
    int inch = 64, outch = 64, in_h = 64, in_w = 64;
    int8_t *x, *w;
    int32_t *y;
    double prepack_s = 0, wall = 0;
    size_t macs;

    if (threads < 1)
        threads = 1;
    if (threads > 8)
        threads = 8;

    if (conv_alloc(&g, inch, outch, in_h, in_w, 1, 1) != 0) {
        printf("ime-conv3x3: bench alloc failed\n");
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

    macs = (size_t)outch * inch * 9 * g.out_h * g.out_w;

    if (threads == 1) {
        double p0 = now_sec();
        int8_t *xpad = prepack_input(&g, x);
        double p1 = now_sec();
        prepack_s = p1 - p0;
        if (!xpad) {
            printf("ime-conv3x3: prepack failed\n");
            _exit(1);
        }
        conv3x3_run(&g, xpad, y, 0, 0, g.out_h);
        double t0 = now_sec();
        conv3x3_run(&g, xpad, y, 0, 0, g.out_h);
        double t1 = now_sec();
        wall = t1 - t0;
        printf("ime-conv3x3: conv threads=1 wall=%.3f ms %.2f GOPS\n", wall * 1000.0,
               (double)macs / wall / 1e9);
    } else {
        if (pin_cpu(0) != 0) {
            printf("ime-conv3x3: pin cpu0 failed\n");
            _exit(1);
        }
        int8_t *xpad = prepack_alloc(&g);
        if (!xpad) {
            printf("ime-conv3x3: prepack alloc failed\n");
            _exit(1);
        }

        struct worker_arg args[8];
        pthread_t th[8];
        int created = 0;
        size_t in_per = (g.in_h + threads - 1) / threads;
        size_t out_per = (g.out_h + threads - 1) / threads;
        size_t main_ih1 = in_per > (size_t)g.in_h ? (size_t)g.in_h : in_per;
        size_t main_oh1 = out_per > (size_t)g.out_h ? (size_t)g.out_h : out_per;
        volatile int ready = 0, go = 0, done = 0;

        memset(args, 0, sizeof(args));
        for (int i = 1; i < threads; i++) {
            size_t ih0 = (size_t)i * in_per;
            size_t ih1 = ih0 + in_per;
            size_t oh0 = (size_t)i * out_per;
            size_t oh1 = oh0 + out_per;
            if (ih1 > (size_t)g.in_h)
                ih1 = g.in_h;
            if (oh1 > (size_t)g.out_h)
                oh1 = g.out_h;
            if (ih0 >= (size_t)g.in_h)
                break;
            args[i].g = &g;
            args[i].x = x;
            args[i].xpad = xpad;
            args[i].y = y;
            args[i].tid = i;
            args[i].ih0 = (int)ih0;
            args[i].ih1 = (int)ih1;
            args[i].oh0 = (int)oh0;
            args[i].oh1 = (int)oh1;
            args[i].cpu = i;
            args[i].ready = &ready;
            args[i].go = &go;
            args[i].done = &done;
            if (pthread_create(&th[i], NULL, worker, &args[i]) != 0)
                break;
            pthread_detach(th[i]);
            created++;
        }

        double q0 = now_sec();
        prepack_rows(&g, x, xpad, 0, (int)main_ih1);
        double main_prepack = now_sec() - q0;
        while (ready < created)
            sched_yield();

        prepack_s = main_prepack;
        for (int i = 1; i <= created; i++)
            if (args[i].prepack_sec > prepack_s)
                prepack_s = args[i].prepack_sec;

        double t0 = now_sec();
        go = 1;
        conv3x3_run(&g, xpad, y, 0, 0, (int)main_oh1);
        double main_sec = now_sec() - t0;
        while (done < created)
            sched_yield();
        double t1 = now_sec();
        wall = t1 - t0;

        int ok = 1;
        printf("ime-conv3x3: worker0 cpu=0 prepack=%.3f rows[0,%zu) conv=%.3f ms\n",
               main_prepack * 1000.0, main_oh1, main_sec * 1000.0);
        for (int i = 1; i <= created; i++) {
            if (args[i].rc != 0 || args[i].actual != args[i].cpu) {
                printf("ime-conv3x3: worker%d pin failed rc=%d actual=%d\n", i, args[i].rc,
                       args[i].actual);
                continue;
            }
            ok++;
            printf("ime-conv3x3: worker%d cpu=%d prepack=%.3f rows[%d,%d) conv=%.3f ms\n", i,
                   args[i].actual, args[i].prepack_sec * 1000.0, args[i].oh0, args[i].oh1,
                   args[i].sec * 1000.0);
        }
        printf("ime-conv3x3: prepack threads=%d wall=%.3f ms\n", created + 1,
               prepack_s * 1000.0);
        printf("ime-conv3x3: conv threads=%d wall=%.3f ms %.2f GOPS\n", ok, wall * 1000.0,
               (double)macs * ok / threads / wall / 1e9);
    }

    printf("ime-conv3x3: bench %dx%dx%d -> %dx%dx%d, prepack=%.3f ms, conv=%.3f ms, %.2f GOPS\n",
           inch, in_h, in_w, outch, g.out_h, g.out_w, prepack_s * 1000.0, wall * 1000.0,
           (double)macs / wall / 1e9);
    printf("ime-conv3x3: layer prepack+conv = %.3f ms\n", (prepack_s + wall) * 1000.0);
    _exit(0);
}

int main(int argc, char **argv)
{
    int threads = argc > 1 ? atoi(argv[1]) : 1;

    if (pin_cpu(0) != 0) {
        printf("ime-conv3x3: pin cpu0 failed\n");
        return 1;
    }
    if (correct_test() != 0)
        return 1;
    bench(threads);
    return 0;
}
