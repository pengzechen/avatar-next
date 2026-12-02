// SPDX-License-Identifier: MIT
//
// ConvolutionIME3x3 — ncnn 3x3 int8 conv on X100 IME 4x8x4.
//
// fp32 in/out, 层内 int8 量化。每个输出空间 block（4 列）把 9 个 tap
// 拼成 ktotal=9*ktiles 的 A，然后用标准 vmadot 一次累加。
// 单线程；8 线程版本在算子库里调通后再接。

#include "convolution_ime3x3.h"

#include "layer/fused_activation.h"
#include "mat.h"
#include "option.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

extern "C" void ime_gemm_tile_x100(const signed char* a, const signed char* b, int* c, size_t ktiles);
extern "C" void ime_vstart_zero(void);

static inline unsigned long long ld64(const signed char* p)
{
    unsigned long long v;
    std::memcpy(&v, p, 8);
    return v;
}

static inline void st64(signed char* p, unsigned long long v)
{
    std::memcpy(p, &v, 8);
}

ConvolutionIME3x3::ConvolutionIME3x3()
{
    one_blob_only = true;
    support_packing = false;
    num_output = 0;
    kernel_w = kernel_h = 3;
    dilation_w = dilation_h = 1;
    stride_w = stride_h = 1;
    pad_left = pad_right = pad_top = pad_bottom = 0;
    bias_term = 0;
    weight_data_size = 0;
    int8_scale_term = 0;
    activation_type = 0;
    num_input = 0;
    kpad = ktiles = ktotal = mtiles = 0;
}

int ConvolutionIME3x3::load_param(const ncnn::ParamDict& pd)
{
    num_output = pd.get(0, 0);
    kernel_w = pd.get(1, 0);
    kernel_h = pd.get(11, kernel_w);
    dilation_w = pd.get(2, 1);
    dilation_h = pd.get(12, dilation_w);
    stride_w = pd.get(3, 1);
    stride_h = pd.get(13, stride_w);
    pad_left = pd.get(4, 0);
    pad_right = pd.get(15, pad_left);
    pad_top = pd.get(14, pad_left);
    pad_bottom = pd.get(16, pad_top);
    bias_term = pd.get(5, 0);
    weight_data_size = pd.get(6, 0);
    int8_scale_term = pd.get(8, 0);
    activation_type = pd.get(9, 0);
    activation_params = pd.get(10, ncnn::Mat());

    if (kernel_w != 3 || kernel_h != 3 || dilation_w != 1 || dilation_h != 1)
        return -1;
    if (stride_w < 1 || stride_w > 2 || stride_h < 1 || stride_h > 2)
        return -1;
    if (pad_left < 0 || pad_left > 1 || pad_right < 0 || pad_right > 1 ||
        pad_top < 0 || pad_top > 1 || pad_bottom < 0 || pad_bottom > 1)
        return -1;
    if (int8_scale_term != 0)
        return -1;
    if (num_output <= 0 || num_output % 4 != 0 || weight_data_size <= 0)
        return -1;
    if (weight_data_size % (num_output * 9) != 0)
        return -1;
    num_input = weight_data_size / num_output / 9;
    if (num_input <= 0)
        return -1;
    return 0;
}

int ConvolutionIME3x3::load_model(const ncnn::ModelBin& mb)
{
    weight_data = mb.load(weight_data_size, 0);
    if (weight_data.empty())
        return -100;
    if (bias_term)
    {
        bias_data = mb.load(num_output, 1);
        if (bias_data.empty())
            return -100;
    }
    return 0;
}

int ConvolutionIME3x3::create_pipeline(const ncnn::Option& opt)
{
    (void)opt;

    kpad = (num_input + 7) & ~7;
    ktiles = kpad / 8;
    ktotal = 9 * ktiles;
    mtiles = num_output / 4;

    weight_scale.resize(num_output);
    std::vector<signed char> wq((size_t)num_output * 9 * kpad, 0);
    const float* wsrc = (const float*)weight_data;

    for (int o = 0; o < num_output; o++)
    {
        const float* w = wsrc + (size_t)o * num_input * 9;
        float amax = 0.f;
        for (int i = 0; i < num_input * 9; i++)
            amax = std::max(amax, std::fabs(w[i]));
        float s = amax > 0.f ? amax / 127.f : 1.f;
        weight_scale[o] = s;
        for (int tap = 0; tap < 9; tap++)
            for (int c = 0; c < num_input; c++)
            {
                float v = w[c * 9 + tap] / s;
                int q = (int)std::lround(v);
                q = std::max(-127, std::min(127, q));
                wq[((size_t)o * 9 + tap) * kpad + c] = (signed char)q;
            }
    }

    weight_tiles.assign(((size_t)mtiles * ktotal * 32 + 7) / 8, 0);
    signed char* a = (signed char*)weight_tiles.data();
    for (int it = 0; it < mtiles; it++)
        for (int tap = 0; tap < 9; tap++)
            for (int kt = 0; kt < ktiles; kt++)
            {
                signed char* dst = a + ((size_t)it * ktotal + tap * ktiles + kt) * 32;
                for (int m = 0; m < 4; m++)
                    for (int k = 0; k < 8; k++)
                        dst[m * 8 + k] =
                            wq[((size_t)(it * 4 + m) * 9 + tap) * kpad + kt * 8 + k];
            }
    return 0;
}

int ConvolutionIME3x3::forward(const ncnn::Mat& bottom_blob, ncnn::Mat& top_blob,
                               const ncnn::Option& opt) const
{
    (void)opt;

    if (bottom_blob.elempack != 1 || bottom_blob.c != num_input)
        return -1;

    const int in_w = bottom_blob.w;
    const int in_h = bottom_blob.h;
    const int inN = in_w * in_h;
    const int out_w = (in_w + pad_left + pad_right - 3) / stride_w + 1;
    const int out_h = (in_h + pad_top + pad_bottom - 3) / stride_h + 1;
    if (out_w <= 0 || out_h <= 0)
        return -1;
    const int Nout = out_w * out_h;
    if (Nout % 4 != 0)
        return -1;

    float xmax = 0.f;
    for (int c = 0; c < num_input; c++)
    {
        const float* p = bottom_blob.channel(c);
        for (int i = 0; i < inN; i++)
            xmax = std::max(xmax, std::fabs(p[i]));
    }
    const float xscale = xmax > 0.f ? xmax / 127.f : 1.f;

    std::vector<unsigned int> xq32(((size_t)num_input * inN + 3) / 4, 0);
    signed char* xq = (signed char*)xq32.data();
    for (int c = 0; c < num_input; c++)
    {
        const float* p = bottom_blob.channel(c);
        signed char* q = xq + (size_t)c * inN;
        for (int i = 0; i < inN; i++)
        {
            int v = (int)std::lround(p[i] / xscale);
            q[i] = (signed char)std::max(-127, std::min(127, v));
        }
    }

    const int ph = in_h + 2 * pad_top;
    const int pw = in_w + 2 * pad_left;
    std::vector<unsigned int> xpad32(((size_t)ph * pw * kpad + 3) / 4, 0);
    signed char* xpad = (signed char*)xpad32.data();

    for (int ih = 0; ih < in_h; ih++)
        for (int iw0 = 0; iw0 < in_w; iw0 += 8)
        {
            int n = in_w - iw0;
            if (n > 8)
                n = 8;
            for (int c0 = 0; c0 < kpad; c0 += 8)
            {
                unsigned long long r[8];
                for (int c = 0; c < 8; c++)
                {
                    int cc = c0 + c;
                    if (cc < num_input && n == 8)
                        r[c] = ld64(xq + (size_t)cc * inN + ih * in_w + iw0);
                    else if (cc < num_input)
                    {
                        unsigned long long v = 0;
                        const signed char* src = xq + (size_t)cc * inN + ih * in_w + iw0;
                        for (int j = 0; j < n; j++)
                            v |= (unsigned long long)(unsigned char)src[j] << (8 * j);
                        r[c] = v;
                    }
                    else
                        r[c] = 0;
                }
                for (int j = 0; j < n; j++)
                {
                    unsigned long long col = 0;
                    for (int c = 0; c < 8; c++)
                        col |= ((r[c] >> (8 * j)) & 0xff) << (8 * c);
                    st64(xpad + ((size_t)(ih + pad_top) * pw + iw0 + j + pad_left) * kpad + c0,
                         col);
                }
            }
        }

    std::vector<unsigned int> a32(((size_t)ktotal * 32 + 3) / 4, 0);
    signed char* a = (signed char*)a32.data();
    int cbuf[16];

    top_blob.create(out_w, out_h, num_output, (size_t)4u);
    if (top_blob.empty())
        return -100;

    ime_vstart_zero();

    for (int oh = 0; oh < out_h; oh++)
        for (int ow0 = 0; ow0 < out_w; ow0 += 4)
        {
            for (int tap = 0; tap < 9; tap++)
            {
                int ky = tap / 3;
                int kx = tap % 3;
                int phh = oh * stride_h + ky;
                for (int kt = 0; kt < ktiles; kt++)
                {
                    signed char* dst = a + ((tap * ktiles + kt) * 32);
                    if (ow0 + 4 <= out_w)
                    {
                        const signed char* base =
                            xpad + ((size_t)phh * pw + ow0 * stride_w + kx) * kpad + kt * 8;
                        unsigned long long* d = (unsigned long long*)dst;
                        d[0] = ld64(base);
                        d[1] = ld64(base + (size_t)stride_w * kpad);
                        d[2] = ld64(base + (size_t)2 * stride_w * kpad);
                        d[3] = ld64(base + (size_t)3 * stride_w * kpad);
                    }
                    else
                    {
                        for (int m = 0; m < 4; m++)
                        {
                            int ow = ow0 + m;
                            if (ow >= out_w)
                            {
                                std::memset(dst + m * 8, 0, 8);
                                continue;
                            }
                            int pcol = ow * stride_w + kx;
                            std::memcpy(dst + m * 8,
                                        xpad + ((size_t)phh * pw + pcol) * kpad + kt * 8, 8);
                        }
                    }
                }
            }

            for (int it = 0; it < mtiles; it++)
            {
                const signed char* b =
                    (const signed char*)weight_tiles.data() + (size_t)it * ktotal * 32;
                ime_gemm_tile_x100(a, b, cbuf, (size_t)ktotal);

                for (int m = 0; m < 4; m++)
                {
                    int ow = ow0 + m;
                    if (ow >= out_w)
                        break;
                    for (int n = 0; n < 4; n++)
                    {
                        int o = it * 4 + n;
                        float scale = weight_scale[o] * xscale;
                        float bias = bias_term ? bias_data[o] : 0.f;
                        float v = cbuf[m * 4 + n] * scale + bias;
                        float* out = top_blob.channel(o);
                        out[oh * out_w + ow] =
                            activation_ss(v, activation_type, activation_params);
                    }
                }
            }
        }

    return 0;
}

ncnn::Layer* ConvolutionIME3x3_create(void*)
{
    return new ConvolutionIME3x3;
}
