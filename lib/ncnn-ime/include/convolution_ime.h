// SPDX-License-Identifier: MIT
#ifndef AVATAR_NCNN_CONVOLUTION_IME_H
#define AVATAR_NCNN_CONVOLUTION_IME_H

#include "layer.h"

#include <vector>

class ConvolutionIME : public ncnn::Layer
{
public:
    ConvolutionIME();

    int load_param(const ncnn::ParamDict& pd) override;
    int load_model(const ncnn::ModelBin& mb) override;
    int create_pipeline(const ncnn::Option& opt) override;
    int forward(const ncnn::Mat& bottom_blob, ncnn::Mat& top_blob, const ncnn::Option& opt) const override;

public:
    int num_output;
    int kernel_w;
    int kernel_h;
    int dilation_w;
    int dilation_h;
    int stride_w;
    int stride_h;
    int pad_left;
    int pad_right;
    int pad_top;
    int pad_bottom;
    int bias_term;
    int weight_data_size;
    int int8_scale_term;
    int activation_type;
    ncnn::Mat activation_params;

    ncnn::Mat weight_data;
    ncnn::Mat bias_data;

    int num_input;
    int ktiles;
    int mtiles;

    std::vector<unsigned long long> weight_tiles; // packed A, 8-byte aligned
    std::vector<float> weight_scale;              // per output channel
};

ncnn::Layer* ConvolutionIME_create(void* userdata);

#endif
