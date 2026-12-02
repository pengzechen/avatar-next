// SPDX-License-Identifier: MIT
#ifndef AVATAR_NCNN_CONVOLUTION_IME3X3_H
#define AVATAR_NCNN_CONVOLUTION_IME3X3_H

#include "layer.h"
#include <vector>

class ConvolutionIME3x3 : public ncnn::Layer
{
public:
    ConvolutionIME3x3();

    int load_param(const ncnn::ParamDict& pd) override;
    int load_model(const ncnn::ModelBin& mb) override;
    int create_pipeline(const ncnn::Option& opt) override;
    int forward(const ncnn::Mat& bottom_blob, ncnn::Mat& top_blob, const ncnn::Option& opt) const override;

public:
    int num_output;
    int kernel_w, kernel_h;
    int dilation_w, dilation_h;
    int stride_w, stride_h;
    int pad_left, pad_right, pad_top, pad_bottom;
    int bias_term;
    int weight_data_size;
    int int8_scale_term;
    int activation_type;
    ncnn::Mat activation_params;

    ncnn::Mat weight_data;
    ncnn::Mat bias_data;

    int num_input;
    int kpad, ktiles, ktotal, mtiles;
    std::vector<unsigned long long> weight_tiles;
    std::vector<float> weight_scale;
};

ncnn::Layer* ConvolutionIME3x3_create(void* userdata);

#endif
