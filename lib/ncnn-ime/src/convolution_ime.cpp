// SPDX-License-Identifier: MIT
//
// ConvolutionIME — 1x1, stride 1, pad 0, group 1, X100 IME 4x8x4.
//
// fp32 ncnn model in, fp32 out:
//   - 每个输出通道量化权重（per-channel scale）
//   - 每层输入 per-tensor 量化
//   - A=W[4][8], B=X^T[4 空间][8 通道]
//   - ime_gemm_tile_x100 做 K 累加，C 是 4x4 int32
//   - 反量化 + bias + activation
//
// 第一版单线程；8 X100 worker 的 persistent pool 后续加。

#include "convolution_ime.h"

#include "layer/fused_activation.h"
#include "mat.h"
#include "option.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

extern "C" void ime_gemm_tile_x100(const signed char* a, const signed char* b, int* c, size_t ktiles);
extern "C" void ime_vstart_zero(void);

ConvolutionIME::ConvolutionIME()
{
    one_blob_only = true;
    support_packing = false;

    num_output = 0;
    kernel_w = 1;
    kernel_h = 1;
    dilation_w = 1;
    dilation_h = 1;
    stride_w = 1;
    stride_h = 1;
    pad_left = 0;
    pad_right = 0;
    pad_top = 0;
    pad_bottom = 0;
    bias_term = 0;
    weight_data_size = 0;
    int8_scale_term = 0;
    activation_type = 0;
    num_input = 0;
    ktiles = 0;
    mtiles = 0;
}

int ConvolutionIME::load_param(const ncnn::ParamDict& pd)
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

    if (kernel_w != 1 || kernel_h != 1 || dilation_w != 1 || dilation_h != 1 ||
        stride_w != 1 || stride_h != 1 || pad_left || pad_right || pad_top || pad_bottom)
        return -1;
    if (int8_scale_term != 0)
        return -1;
    if (num_output <= 0 || num_output % 4 != 0 || weight_data_size <= 0 ||
        weight_data_size % num_output != 0)
        return -1;

    num_input = weight_data_size / num_output;
    if (num_input % 8 != 0)
        return -1;

    ktiles = num_input / 8;
    mtiles = num_output / 4;
    return 0;
}

int ConvolutionIME::load_model(const ncnn::ModelBin& mb)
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

int ConvolutionIME::create_pipeline(const ncnn::Option& opt)
{
    (void)opt;

    // per-output-channel int8 quantization
    weight_scale.resize(num_output);
    std::vector<signed char> wq((size_t)weight_data_size);

    for (int o = 0; o < num_output; o++)
    {
        const float* w = (const float*)weight_data;
        w += (size_t)o * num_input;
        float amax = 0.f;
        for (int k = 0; k < num_input; k++)
            amax = std::max(amax, std::fabs(w[k]));
        float s = amax > 0.f ? amax / 127.f : 1.f;
        weight_scale[o] = s;
        for (int k = 0; k < num_input; k++)
        {
            float v = w[k] / s;
            int q = (int)std::lround(v);
            q = std::max(-127, std::min(127, q));
            wq[(size_t)o * num_input + k] = (signed char)q;
        }
    }

    // packed A: [mtiles][ktiles][4][8]
    weight_tiles.assign(((size_t)mtiles * ktiles * 32 + 7) / 8, 0);
    signed char* a = (signed char*)weight_tiles.data();
    for (int it = 0; it < mtiles; it++)
        for (int kt = 0; kt < ktiles; kt++)
        {
            signed char* dst = a + ((size_t)it * ktiles + kt) * 32;
            for (int m = 0; m < 4; m++)
                for (int k = 0; k < 8; k++)
                    dst[m * 8 + k] = wq[(size_t)(it * 4 + m) * num_input + kt * 8 + k];
        }

    return 0;
}

int ConvolutionIME::forward(const ncnn::Mat& bottom_blob, ncnn::Mat& top_blob, const ncnn::Option& opt) const
{
    (void)opt;

    if (bottom_blob.elempack != 1 || bottom_blob.c != num_input)
        return -1;

    const int w = bottom_blob.w;
    const int h = bottom_blob.h;
    const int N = w * h;
    if (N % 4 != 0)
        return -1;

    const int ntiles = N / 4;

    // input per-tensor quantization
    float xmax = 0.f;
    for (int c = 0; c < num_input; c++)
    {
        const float* p = bottom_blob.channel(c);
        for (int i = 0; i < N; i++)
            xmax = std::max(xmax, std::fabs(p[i]));
    }
    const float xscale = xmax > 0.f ? xmax / 127.f : 1.f;

    std::vector<unsigned int> xq32(((size_t)num_input * N + 3) / 4, 0);
    signed char* xq = (signed char*)xq32.data();
    for (int c = 0; c < num_input; c++)
    {
        const float* p = bottom_blob.channel(c);
        signed char* q = xq + (size_t)c * N;
        for (int i = 0; i < N; i++)
        {
            int v = (int)std::lround(p[i] / xscale);
            q[i] = (signed char)std::max(-127, std::min(127, v));
        }
    }

    // pack B: [ntiles][ktiles][4][8]
    std::vector<unsigned long long> b64(((size_t)ntiles * ktiles * 32 + 7) / 8, 0);
    signed char* b = (signed char*)b64.data();
    const size_t JT_BLOCK = 64;

    for (size_t kt = 0; kt < (size_t)ktiles; kt++)
    {
        for (size_t jtb = 0; jtb < (size_t)ntiles; jtb += JT_BLOCK)
        {
            size_t tcount = (size_t)ntiles - jtb;
            if (tcount > JT_BLOCK)
                tcount = JT_BLOCK;

            for (size_t t = 0; t < tcount; t++)
            {
                unsigned long long r0 = 0, r1 = 0, r2 = 0, r3 = 0;
                for (size_t k = 0; k < 8; k++)
                {
                    const signed char* src = xq + (kt * 8 + k) * N + jtb * 4 + t * 4;
                    unsigned int word;
                    std::memcpy(&word, src, 4);
                    r0 |= (unsigned long long)(word & 0xff) << (8 * k);
                    r1 |= (unsigned long long)((word >> 8) & 0xff) << (8 * k);
                    r2 |= (unsigned long long)((word >> 16) & 0xff) << (8 * k);
                    r3 |= (unsigned long long)((word >> 24) & 0xff) << (8 * k);
                }
                signed char* dst = b + ((jtb + t) * ktiles + kt) * 32;
                unsigned long long* d = (unsigned long long*)dst;
                d[0] = r0;
                d[1] = r1;
                d[2] = r2;
                d[3] = r3;
            }
        }
    }

    std::vector<int> c32((size_t)mtiles * ntiles * 16, 0);
    ime_vstart_zero();
    for (int it = 0; it < mtiles; it++)
    {
        const signed char* a = (const signed char*)weight_tiles.data() + (size_t)it * ktiles * 32;
        for (int jt = 0; jt < ntiles; jt++)
        {
            const signed char* bt = b + ((size_t)jt * ktiles) * 32;
            int* c = c32.data() + ((size_t)it * ntiles + jt) * 16;
            ime_gemm_tile_x100(a, bt, c, (size_t)ktiles);
        }
    }

    top_blob.create(w, h, num_output, (size_t)4u);
    if (top_blob.empty())
        return -100;

    for (int it = 0; it < mtiles; it++)
    {
        for (int jt = 0; jt < ntiles; jt++)
        {
            const int* c = c32.data() + ((size_t)it * ntiles + jt) * 16;
            for (int m = 0; m < 4; m++)
            {
                int o = it * 4 + m;
                float scale = weight_scale[o] * xscale;
                float bias = bias_term ? bias_data[o] : 0.f;
                float* out = top_blob.channel(o);
                for (int n = 0; n < 4; n++)
                {
                    int p = jt * 4 + n;
                    float v = c[m * 4 + n] * scale + bias;
                    out[p] = activation_ss(v, activation_type, activation_params);
                }
            }
        }
    }

    return 0;
}

ncnn::Layer* ConvolutionIME_create(void*)
{
    return new ConvolutionIME;
}
