#!/bin/bash
# SPDX-License-Identifier: MIT
#
# tools/build_redis.sh — 为 Avatar OS 交叉编译静态 musl Redis
#
# 用法：
#   tools/build_redis.sh aarch64|riscv64|x86_64
#
# 可选环境变量：
#   REDIS_SRC=/path/to/redis-7.4.2  已有源码目录（默认 apps/redis-7.4.2，
#                                   不存在时下载 release tarball）
#   REDIS_VERSION=7.4.2
#
# 产物（rootfs 的 make_rootfs.sh 自动装到 /bin/redis-server、/bin/redis-cli）：
#   apps/redis-server-<arch>
#   apps/redis-cli-<arch>
#
# 两个关键选择：
#   1. MALLOC=libc —— Redis 默认 jemalloc 对 musl/静态链接不友好，而且
#      Avatar 的 mmap 语义还不适合 jemalloc 的大块保留区。
#   2. -static -fno-pie -no-pie —— 非 PIE 静态可执行。静态 PIE 也能构建，
#      但 Redis 的 .init_array 在 Avatar 的 ELF loader 下出现过未重定位
#      的函数指针（__libc_start_init 里 call *(%rbx) 跳到非规范地址），
#      非 PIE 先绕开这条路径。
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
ARCH=${1:?usage: tools/build_redis.sh aarch64|riscv64|x86_64}
REDIS_VERSION=${REDIS_VERSION:-7.4.2}

case "$ARCH" in
    aarch64) CC=${CC:-aarch64-linux-musl-gcc}; STRIP=${STRIP:-aarch64-linux-musl-strip} ;;
    riscv64) CC=${CC:-riscv64-linux-musl-gcc}; STRIP=${STRIP:-riscv64-linux-musl-strip} ;;
    x86_64)  CC=${CC:-x86_64-linux-musl-gcc};  STRIP=${STRIP:-x86_64-linux-musl-strip} ;;
    *) echo "unsupported arch: $ARCH" >&2; exit 1 ;;
esac
command -v "$CC" >/dev/null || { echo "missing toolchain: $CC" >&2; exit 1; }

SRC=${REDIS_SRC:-}
if [ -z "$SRC" ] && [ -d "$ROOT/apps/redis-$REDIS_VERSION" ]; then
    SRC="$ROOT/apps/redis-$REDIS_VERSION"
fi
if [ -z "$SRC" ]; then
    TARBALL=${REDIS_TARBALL:-/tmp/redis-$REDIS_VERSION.tar.gz}
    if [ ! -f "$TARBALL" ]; then
        echo "==> downloading Redis $REDIS_VERSION"
        curl -fL --max-time 180 -o "$TARBALL" \
            "https://download.redis.io/releases/redis-$REDIS_VERSION.tar.gz"
    fi
    SRC=$(mktemp -d /tmp/avatar-redis-src-XXXXXX)
    tar xzf "$TARBALL" -C "$SRC" --strip-components=1
fi
echo "==> Redis source: $SRC"
[ -f "$SRC/Makefile" ] && [ -d "$SRC/src" ] || { echo "not a Redis source tree: $SRC" >&2; exit 1; }

BUILD=$(mktemp -d /tmp/avatar-redis-build-$ARCH-XXXXXX)
trap 'rm -rf "$BUILD"' EXIT
cp -a "$SRC"/. "$BUILD"/
cd "$BUILD"
make distclean >/dev/null 2>&1 || true

echo "==> building Redis $REDIS_VERSION for $ARCH (static musl)"
make -j"$(nproc)" \
    CC="$CC" \
    MALLOC=libc \
    BUILD_TLS=no \
    USE_SYSTEMD=no \
    CFLAGS="-O2 -static -fno-pie" \
    LDFLAGS="-static -no-pie" \
    > /tmp/redis-build-$ARCH.log 2>&1

install -m 0755 src/redis-server "$ROOT/apps/redis-server-$ARCH"
install -m 0755 src/redis-cli "$ROOT/apps/redis-cli-$ARCH"
if command -v "$STRIP" >/dev/null 2>&1; then
    "$STRIP" -s "$ROOT/apps/redis-server-$ARCH" "$ROOT/apps/redis-cli-$ARCH"
fi
echo "built apps/redis-server-$ARCH, apps/redis-cli-$ARCH"
