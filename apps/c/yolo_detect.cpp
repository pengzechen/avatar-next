// SPDX-License-Identifier: MIT
/*
   yolo-detect — Avatar OS 上的 YOLOv8 检测 demo（ncnn / RISC-V RVV）

   为什么是 ncnn：
     - 纯 musl + C++ 静态链接，不依赖 glibc / OpenCV / 厂商闭源运行时；
     - 自带 RISC-V RVV 卷积/池化内核，能在 K3 A100（VLEN=1024）上跑；
     - 模型用 onnx2ncnn 离线转换，运行期只读 .param/.bin。

   用法：
     yolo-detect <model.param> <model.bin> <image.ppm> [threads] [iters] [out.ppm]

   模型：YOLOv8 detect，输入 [1,3,640,640]（RGB，/255），输出 [1,84,8400]
   （前 4 行 cx,cy,w,h，后 80 行 COCO 类别分数，已在模型里做过 DFL）。
   本程序做 letterbox、前向、阈值/NMS，并把框画到 out.ppm 上。

   执行类：先写 /proc/set_ai_thread 把当前任务标成 AI 类，再 pthread_create
   一个 worker；worker 及其 ncnn 线程池（创建时继承 exec_class）都落到 A100。
   主线程留在 X100 只做 I/O。
*/

#include <errno.h>
#include <float.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "net.h"
#include "convolution_ime.h"
#include "convolution_ime3x3.h"

#define YOLO_INPUT 640
#define MAX_OBJECTS 256

static const char *g_coco80[80] = {
    "person", "bicycle", "car", "motorcycle", "airplane", "bus", "train", "truck", "boat",
    "traffic light", "fire hydrant", "stop sign", "parking meter", "bench", "bird", "cat", "dog",
    "horse", "sheep", "cow", "elephant", "bear", "zebra", "giraffe", "backpack", "umbrella",
    "handbag", "tie", "suitcase", "frisbee", "skis", "snowboard", "sports ball", "kite",
    "baseball bat", "baseball glove", "skateboard", "surfboard", "tennis racket", "bottle",
    "wine glass", "cup", "fork", "knife", "spoon", "bowl", "banana", "apple", "sandwich",
    "orange", "broccoli", "carrot", "hot dog", "pizza", "donut", "cake", "chair", "couch",
    "potted plant", "bed", "dining table", "toilet", "tv", "laptop", "mouse", "remote",
    "keyboard", "cell phone", "microwave", "oven", "toaster", "sink", "refrigerator", "book",
    "clock", "vase", "scissors", "teddy bear", "hair drier", "toothbrush",
};

struct object {
    float x, y, w, h;
    int label;
    float prob;
};

struct image {
    int w, h;
    uint8_t *rgb; /* w*h*3 */
};

struct job {
    const char *param_path;
    const char *bin_path;
    const char *out_path;
    struct image img;
    int threads;
    int iters;
    float prob_threshold;
    float nms_threshold;
};

static int cur_cpu(void)
{
    unsigned cpu = 0;

    if (syscall(SYS_getcpu, &cpu, NULL, NULL) != 0)
        return -1;
    return (int)cpu;
}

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

/* ── 最简 PPM(P6) 读写，避免引入图像库 ─────────────────────────── */
static int ppm_read(const char *path, struct image *img)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        printf("yolo: open image '%s' failed: %s\n", path, strerror(errno));
        return -1;
    }

    char magic[3] = {0};
    int w = 0, h = 0, maxv = 0;

    if (fscanf(f, "%2s", magic) != 1 || strcmp(magic, "P6") != 0) {
        printf("yolo: '%s' is not P6 PPM\n", path);
        fclose(f);
        return -1;
    }

    /* 跳过空白与 # 注释 */
    for (;;) {
        int c = fgetc(f);
        if (c == '#') {
            while (c != '\n' && c != EOF)
                c = fgetc(f);
        } else if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            continue;
        } else {
            ungetc(c, f);
            break;
        }
    }

    if (fscanf(f, "%d %d %d", &w, &h, &maxv) != 3 || w <= 0 || h <= 0 || maxv != 255) {
        printf("yolo: bad PPM header (%d %d %d)\n", w, h, maxv);
        fclose(f);
        return -1;
    }
    /* 头部后必须恰好一个空白字节 */
    fgetc(f);

    size_t n = (size_t)w * (size_t)h * 3;
    img->rgb = (uint8_t *)malloc(n);
    if (!img->rgb) {
        fclose(f);
        return -1;
    }
    if (fread(img->rgb, 1, n, f) != n) {
        printf("yolo: short PPM read\n");
        free(img->rgb);
        img->rgb = NULL;
        fclose(f);
        return -1;
    }
    fclose(f);
    img->w = w;
    img->h = h;
    return 0;
}

static int ppm_write_rgb(const char *path, const struct image *img)
{
    FILE *f = fopen(path, "wb");
    if (!f) {
        printf("yolo: write image '%s' failed: %s\n", path, strerror(errno));
        return -1;
    }
    fprintf(f, "P6\n%d %d\n255\n", img->w, img->h);
    fwrite(img->rgb, 1, (size_t)img->w * img->h * 3, f);
    fclose(f);
    return 0;
}

static void draw_rect(struct image *img, int x0, int y0, int x1, int y1, int cls)
{
    static const uint8_t palette[6][3] = {
        {255, 0, 0}, {0, 255, 0}, {0, 0, 255}, {255, 255, 0}, {255, 0, 255}, {0, 255, 255},
    };
    const uint8_t *c = palette[cls % 6];

    if (x0 < 0)
        x0 = 0;
    if (y0 < 0)
        y0 = 0;
    if (x1 >= img->w)
        x1 = img->w - 1;
    if (y1 >= img->h)
        y1 = img->h - 1;

    for (int t = 0; t < 3; t++) {
        int yy0 = y0 + t, yy1 = y1 - t, xx0 = x0 + t, xx1 = x1 - t;
        if (yy0 <= yy1) {
            for (int x = x0; x <= x1; x++)
                memcpy(img->rgb + ((size_t)yy0 * img->w + x) * 3, c, 3);
            for (int x = x0; x <= x1; x++)
                memcpy(img->rgb + ((size_t)yy1 * img->w + x) * 3, c, 3);
        }
        if (xx0 <= xx1) {
            for (int y = y0; y <= y1; y++) {
                memcpy(img->rgb + ((size_t)y * img->w + xx0) * 3, c, 3);
                memcpy(img->rgb + ((size_t)y * img->w + xx1) * 3, c, 3);
            }
        }
    }
}

/* ── letterbox + 归一化 ─────────────────────────────────────────── */
static ncnn::Mat preprocess(const struct image *img, float *out_scale, int *out_pad_w, int *out_pad_h)
{
    int w = img->w, h = img->h;
    float scale;

    if (w > h) {
        scale = (float)YOLO_INPUT / w;
        w = YOLO_INPUT;
        h = (int)(h * scale);
    } else {
        scale = (float)YOLO_INPUT / h;
        h = YOLO_INPUT;
        w = (int)(w * scale);
    }

    ncnn::Mat in = ncnn::Mat::from_pixels_resize(img->rgb, ncnn::Mat::PIXEL_RGB, img->w, img->h, w, h);

    int wpad = (w + 31) / 32 * 32 - w;
    int hpad = (h + 31) / 32 * 32 - h;

    ncnn::Mat in_pad;
    ncnn::copy_make_border(in, in_pad, hpad / 2, hpad - hpad / 2, wpad / 2, wpad - wpad / 2,
                           ncnn::BORDER_CONSTANT, 114.f);

    const float norm_vals[3] = {1 / 255.f, 1 / 255.f, 1 / 255.f};
    in_pad.substract_mean_normalize(0, norm_vals);

    *out_scale = scale;
    *out_pad_w = wpad;
    *out_pad_h = hpad;
    return in_pad;
}

static float iou(const struct object *a, const struct object *b)
{
    float x0 = a->x > b->x ? a->x : b->x;
    float y0 = a->y > b->y ? a->y : b->y;
    float x1 = (a->x + a->w) < (b->x + b->w) ? (a->x + a->w) : (b->x + b->w);
    float y1 = (a->y + a->h) < (b->y + b->h) ? (a->y + a->h) : (b->y + b->h);
    float iw = x1 - x0, ih = y1 - y0;

    if (iw <= 0 || ih <= 0)
        return 0.f;
    float inter = iw * ih;
    return inter / (a->w * a->h + b->w * b->h - inter);
}

static int cmp_prob(const void *pa, const void *pb)
{
    const struct object *a = (const struct object *)pa;
    const struct object *b = (const struct object *)pb;
    return a->prob < b->prob ? 1 : (a->prob > b->prob ? -1 : 0);
}

/*
   ncnn yolov8 输出：out.dims=2、w=144、h=8400。
   每一行是一个 anchor 的 144 个值：
     [0..63]   DFL 距离 logits，按 side 优先：side k 占 row[k*16 .. k*16+15]
     [64..143] 80 个类别 logits（要过 sigmoid）
   anchor 顺序是 80x80 → 40x40 → 20x20，各自按 y 行优先。
   与 ncnn examples/yolov8.cpp 的 generate_proposals 一致。
*/
static inline float sigmoidf(float x)
{
    return 1.0f / (1.0f + expf(-x));
}

static int decode(const ncnn::Mat &out, const struct image *img, float scale, int pad_w, int pad_h,
                  float prob_threshold, float nms_threshold, struct object *objs, int max_objs)
{
    (void)img;
    if (out.dims != 2 || out.w != 144 || out.h <= 0) {
        printf("yolo: unexpected output dims=%d w=%d h=%d\n", out.dims, out.w, out.h);
        return -1;
    }

    const int n = out.h; /* 8400 anchors */
    struct object cand[MAX_OBJECTS];
    int ncand = 0;

    for (int i = 0; i < n; i++) {
        const float *r = out.row(i);

        int label = -1;
        float best = -FLT_MAX;
        for (int c = 0; c < 80; c++) {
            float s = r[64 + c];
            if (s > best) {
                best = s;
                label = c;
            }
        }
        float prob = sigmoidf(best);
        if (prob < prob_threshold || label < 0)
            continue;
        if (ncand >= MAX_OBJECTS)
            break;

        float ltrb[4];
        for (int k = 0; k < 4; k++) {
            float m = -FLT_MAX;
            for (int b = 0; b < 16; b++)
                if (r[k * 16 + b] > m)
                    m = r[k * 16 + b];
            float sum = 0.f, dis = 0.f;
            for (int b = 0; b < 16; b++) {
                float e = expf(r[k * 16 + b] - m);
                sum += e;
                dis += (float)b * e;
            }
            ltrb[k] = dis / sum;
        }

        int stride, gw;
        if (i < 6400) {
            stride = 8;
            gw = 80;
        } else if (i < 8000) {
            stride = 16;
            gw = 40;
        } else {
            stride = 32;
            gw = 20;
        }
        int gx = i % gw;
        int gy = (i / gw) % gw; /* 每个 scale 的 gy 范围与 gw 相同（正方形特征图） */

        float cx = (gx + 0.5f) * stride;
        float cy = (gy + 0.5f) * stride;

        struct object *o = &cand[ncand++];
        o->x = (cx - ltrb[0] * stride - pad_w * 0.5f) / scale;
        o->y = (cy - ltrb[1] * stride - pad_h * 0.5f) / scale;
        float x1 = (cx + ltrb[2] * stride - pad_w * 0.5f) / scale;
        float y1 = (cy + ltrb[3] * stride - pad_h * 0.5f) / scale;
        o->w = x1 - o->x;
        o->h = y1 - o->y;
        o->label = label;
        o->prob = prob;
    }

    qsort(cand, (size_t)ncand, sizeof(cand[0]), cmp_prob);

    int kept = 0;
    int used[MAX_OBJECTS] = {0};
    for (int i = 0; i < ncand && kept < max_objs; i++) {
        if (used[i])
            continue;
        objs[kept++] = cand[i];
        for (int j = i + 1; j < ncand; j++) {
            if (used[j] || cand[j].label != cand[i].label)
                continue;
            if (iou(&cand[i], &cand[j]) > nms_threshold)
                used[j] = 1;
        }
    }
    return kept;
}

static void *worker(void *arg)
{
    struct job *j = (struct job *)arg;
    static struct object objs[MAX_OBJECTS];

    ncnn::Net net;
    net.opt.num_threads = j->threads;
    net.opt.use_vulkan_compute = false;

    const bool use_ime = strstr(j->param_path, "ime") != NULL;
    if (use_ime && pin_cpu(0) != 0) {
        printf("yolo: IME pin X100 cpu0 failed\n");
        return NULL;
    }
    printf("yolo: worker start cpu=%d\n", cur_cpu());
    if (use_ime) {
        net.opt.use_packing_layout = false;
        if (net.register_custom_layer("ConvolutionIME", ConvolutionIME_create) != 0 ||
            net.register_custom_layer("ConvolutionIME3x3", ConvolutionIME3x3_create) != 0) {
            printf("yolo: register ConvolutionIME layers failed\n");
            return NULL;
        }
        printf("yolo: IME mode (ConvolutionIME), X100\n");
    }
    net.opt.use_fp16_packed = false;
    net.opt.use_fp16_storage = false;
    net.opt.use_fp16_arithmetic = false;

    if (net.load_param(j->param_path) != 0 || net.load_model(j->bin_path) != 0) {
        printf("yolo: load model failed: %s / %s\n", j->param_path, j->bin_path);
        return NULL;
    }

    float scale = 0.f;
    int pad_w = 0, pad_h = 0;
    ncnn::Mat in = preprocess(&j->img, &scale, &pad_w, &pad_h);

    int count = 0;
    for (int i = 0; i < j->iters + 2; i++) {
        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);

        ncnn::Extractor ex = net.create_extractor();
        ex.input("in0", in);
        ncnn::Mat out;
        if (ex.extract("out0", out) != 0) {
            printf("yolo: extract failed (iter %d)\n", i);
            return NULL;
        }
        clock_gettime(CLOCK_MONOTONIC, &t1);
        double ms = (t1.tv_sec - t0.tv_sec) * 1000.0 + (t1.tv_nsec - t0.tv_nsec) / 1e6;

        if (i < 2) {
            printf("yolo: warmup %d %.2f ms\n", i, ms);
            continue;
        }

        count = decode(out, &j->img, scale, pad_w, pad_h, j->prob_threshold, j->nms_threshold,
                       objs, MAX_OBJECTS);
        printf("yolo: iter %d %.2f ms fps=%.2f objects=%d\n", i - 2, ms, 1000.0 / ms, count);
    }

    /* 用最后一次结果画框并保存 */
    if (j->out_path) {
        for (int i = 0; i < count; i++) {
            int x0 = (int)(objs[i].x + 0.5f);
            int y0 = (int)(objs[i].y + 0.5f);
            int x1 = (int)(objs[i].x + objs[i].w + 0.5f);
            int y1 = (int)(objs[i].y + objs[i].h + 0.5f);
            draw_rect(&j->img, x0, y0, x1, y1, objs[i].label);
        }
        ppm_write_rgb(j->out_path, &j->img);
        printf("yolo: wrote %s\n", j->out_path);
    }

    for (int i = 0; i < count; i++) {
        printf("yolo: %-16s %.3f [%d %d %d %d]\n", g_coco80[objs[i].label], objs[i].prob,
               (int)objs[i].x, (int)objs[i].y, (int)objs[i].w, (int)objs[i].h);
    }

    printf("yolo: worker done cpu=%d\n", cur_cpu());
    return NULL;
}

int main(int argc, char **argv)
{
    struct job j;
    pthread_t th;

    memset(&j, 0, sizeof(j));
    if (argc < 4) {
        printf("usage: %s <model.param> <model.bin> <image.ppm> [threads] [iters] [out.ppm]\n", argv[0]);
        return 2;
    }
    j.param_path = argv[1];
    j.bin_path = argv[2];
    j.threads = argc > 4 ? atoi(argv[4]) : 8;
    j.iters = argc > 5 ? atoi(argv[5]) : 10;
    j.out_path = argc > 6 ? argv[6] : NULL;
    j.prob_threshold = 0.25f;
    j.nms_threshold = 0.45f;

    if (strstr(j.param_path, "ime") != NULL && pin_cpu(0) != 0)
        printf("yolo: WARN IME main pin cpu0 failed\n");
    printf("yolo: main cpu=%d, marking AI...\n", cur_cpu());
    if (strstr(j.param_path, "ime") == NULL) {
        if (mark_ai() != 0) {
            printf("yolo: WARN /proc/set_ai_thread failed, running on X100\n");
        } else {
            printf("yolo: marked AI class (children -> A100 8..15)\n");
        }
    } else {
        printf("yolo: IME model, stay on X100\n");
    }

    if (ppm_read(argv[3], &j.img) != 0)
        return 1;
    printf("yolo: image %dx%d, threads=%d iters=%d\n", j.img.w, j.img.h, j.threads, j.iters);

    /* IME 路径：直接在主线程跑 ncnn，不创建 worker/不 join。
     * 当前内核的 pthread 退出路径在 worker 线程结束时会把 shell 卡住，
     * 主线程 _exit(0) 是稳定收尾方式。 */
    if (strstr(j.param_path, "ime") != NULL) {
        worker(&j);
        _exit(0);
    }

    if (pthread_create(&th, NULL, worker, &j) != 0) {
        printf("yolo: pthread_create failed\n");
        return 1;
    }
    pthread_join(th, NULL);

    /* IME 路径：避免内核 pthread 退出路径在进程收尾时崩溃。 */
    if (strstr(j.param_path, "ime") != NULL)
        _exit(0);

    free(j.img.rgb);
    return 0;
}
