#!/bin/bash
# SPDX-License-Identifier: MIT
# Build yolo-ime (ncnn + ConvolutionIME) for K3 X100.
set -e
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

NCNN_SRC="$ROOT/build/deps/ncnn"
NCNN_BUILD="$ROOT/build/deps/ncnn-build"
ZIG="$ROOT/build/deps/zig-cxx"
OUT="$ROOT/build/k3-riscv64"

python3 tools/ncnn_ime_rewrite.py build/models/y8n.param build/models/y8n-ime.param

"$ZIG" -O2 -static -std=c++17 \
    -I"$NCNN_SRC/src" -I"$NCNN_BUILD/src" -I"$ROOT/lib/ncnn-ime/include" \
    apps/c/yolo_detect.cpp \
    lib/ncnn-ime/src/convolution_ime.cpp \
    lib/ncnn-ime/src/convolution_ime3x3.cpp \
    apps/c/ime_vmadot.S \
    "$NCNN_BUILD/src/libncnn.a" \
    -o "$OUT/yolo-ime" -lpthread -lm

riscv64-linux-musl-strip "$OUT/yolo-ime"
ls -lh "$OUT/yolo-ime"
