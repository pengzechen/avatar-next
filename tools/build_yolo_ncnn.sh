#!/bin/bash
# SPDX-License-Identifier: MIT
#
# tools/build_yolo_ncnn.sh — 用 musl + RVV 构建 ncnn / yolo-detect
#
# 为什么不用仓库默认的 riscv64-linux-musl-gcc（GCC 11.2 / binutils 2.37）：
#   RVV 1.0 的 vsetvli/vle8.v 编码和 intrinsics 需要 GCC 13+ / clang 16+，
#   而 K3 的 A100 是 RVV 1.0（VLEN=1024）。这里用 Zig 0.13 自带的 clang 18
#   加 musl 目标编译；内核仍然用仓库原工具链，两边互不影响。
#
# 依赖（首次准备，见 docs/hetero/K3_YOLO.md）：
#   build/deps/zig-linux-x86_64-0.13.0/     Zig 0.13.0
#   build/deps/ncnn/                        ncnn 20250503 源码
#   build/models/y8n.param / y8n.bin        YOLOv8n ncnn fp32 模型
#
# 用法：
#   tools/build_yolo_ncnn.sh [k3-riscv64|qemu-virt-riscv64]
#
# 产物：
#   build/<platform>/yolo-detect          静态链接的 RVV 用户程序

set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
PLATFORM=${1:-k3-riscv64}
ARCH=riscv64

ZIG=${ZIG:-$ROOT/build/deps/zig-linux-x86_64-0.13.0/zig}
NCNN_DIR=${NCNN_DIR:-$ROOT/build/deps/ncnn}
NCNN_BUILD=${NCNN_BUILD:-$ROOT/build/deps/ncnn-rv}
OUT_DIR=$ROOT/build/$PLATFORM

if [ ! -x "$ZIG" ]; then
    echo "ERROR: Zig not found at $ZIG"
    echo "       download zig-linux-x86_64-0.13.0 from https://ziglang.org/download/"
    echo "       or pass ZIG=/path/to/zig"
    exit 1
fi
if [ ! -f "$NCNN_DIR/CMakeLists.txt" ]; then
    echo "ERROR: ncnn source not found at $NCNN_DIR"
    echo "       git clone --depth 1 --branch 20250503 https://github.com/Tencent/ncnn.git $NCNN_DIR"
    exit 1
fi

mkdir -p "$ROOT/build/deps" "$OUT_DIR"

# Zig 在沙箱/只读 HOME 下会因默认缓存目录失败；全部指到 build/deps
export ZIG_GLOBAL_CACHE_DIR=$ROOT/build/deps/zig-cache
export ZIG_LOCAL_CACHE_DIR=$ROOT/build/deps/zig-cache

# CMake 会把 -march=rv64gcv 传给 zig cc，而 zig 的 -march 语义不同；
# wrapper 里去掉它，统一用 -mcpu=generic_rv64+<features>。
CC_WRAP=$ROOT/build/deps/zig-cc
CXX_WRAP=$ROOT/build/deps/zig-cxx
cat >"$CC_WRAP" <<EOF
#!/bin/bash
export ZIG_GLOBAL_CACHE_DIR="$ROOT/build/deps/zig-cache"
export ZIG_LOCAL_CACHE_DIR="$ROOT/build/deps/zig-cache"
args=()
for a in "\$@"; do
  case "\$a" in
    -march=*|-mcpu=*) continue ;;
  esac
  args+=("\$a")
done
exec "$ZIG" cc -target riscv64-linux-musl -mcpu=generic_rv64+v+a+c+d+f+m -mabi=lp64d "\${args[@]}"
EOF
sed 's/ cc -target/ c++ -target/' "$CC_WRAP" >"$CXX_WRAP"
chmod +x "$CC_WRAP" "$CXX_WRAP"

TOOLCHAIN=$ROOT/build/deps/ncnn-toolchain.cmake
cat >"$TOOLCHAIN" <<EOF
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR riscv64)
set(CMAKE_C_COMPILER $CC_WRAP)
set(CMAKE_CXX_COMPILER $CXX_WRAP)
set(CMAKE_AR /usr/bin/ar)
set(CMAKE_RANLIB /usr/bin/ranlib)
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
EOF

if [ ! -f "$NCNN_BUILD/src/libncnn.a" ]; then
    echo "=== configure ncnn (riscv64 musl + RVV) ==="
    cmake -S "$NCNN_DIR" -B "$NCNN_BUILD" -G Ninja \
        -DCMAKE_TOOLCHAIN_FILE="$TOOLCHAIN" \
        -DCMAKE_BUILD_TYPE=Release \
        -DNCNN_VULKAN=OFF -DNCNN_OPENMP=OFF \
        -DNCNN_BUILD_TOOLS=OFF -DNCNN_BUILD_EXAMPLES=OFF \
        -DNCNN_BUILD_BENCHMARK=OFF -DNCNN_PYTHON=OFF \
        -DNCNN_RUNTIME_CPU=OFF -DNCNN_RVV=ON -DNCNN_STRING=ON \
        -DNCNN_ZFH=OFF -DNCNN_ZVFH=OFF
fi

echo "=== build ncnn ==="
ninja -C "$NCNN_BUILD"

echo "=== build yolo-detect ($PLATFORM) ==="
"$CXX_WRAP" -O2 -static -std=c++17 \
    -I"$NCNN_DIR/src" -I"$NCNN_BUILD/src" \
    "$ROOT/apps/c/yolo_detect.cpp" "$NCNN_BUILD/src/libncnn.a" \
    -o "$OUT_DIR/yolo-detect" -lpthread -lm

if command -v riscv64-linux-musl-strip >/dev/null 2>&1; then
    riscv64-linux-musl-strip "$OUT_DIR/yolo-detect"
fi
ls -lh "$OUT_DIR/yolo-detect"
echo "OK: $OUT_DIR/yolo-detect"
