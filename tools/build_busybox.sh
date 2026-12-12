#!/bin/sh
# SPDX-License-Identifier: MIT
#
# tools/build_busybox.sh — 按 apps/busybox.applets 白名单编译三架构静态 busybox
#
# 用法：
#   tools/build_busybox.sh                # 三架构全编
#   tools/build_busybox.sh x86_64         # 只编一个
#   BUSYBOX_SRC_DIR=/tmp/bb tools/build_busybox.sh   # 复用已解包的源码树
#
# 前置：
#   - apps/busybox-1.37.0.tar.bz2（tools/fetch_bins.sh 拉取，sha256 在
#     tools/bins.manifest 里）
#   - 三套 musl 交叉编译器（aarch64/riscv64/x86_64-linux-musl-gcc）
#
# 产物：apps/busybox-<arch>（静态、已按白名单裁剪；带符号，安装时再 strip）
#
# 为什么不用 defconfig 全量：默认编进 400 个 applet，其中一大半依赖内核
# 没有的 syscall（cgroup/namespace/netlink 等），用户敲了才发现不能用。
# 白名单 + smoke 测试把"支持哪些"变成可验证的事实，见 docs/BUSYBOX.md。

set -eu

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TARBALL="$ROOT/apps/busybox-1.37.0.tar.bz2"
MANIFEST="$ROOT/apps/busybox.applets"
GEN="$ROOT/tools/gen_busybox_config.py"
JOBS="$(nproc 2>/dev/null || echo 4)"

die() { echo "[busybox] ERROR: $*" >&2; exit 1; }
info() { echo "[busybox] $*"; }

[ -f "$TARBALL" ] || die "缺少 $TARBALL（先跑 tools/fetch_bins.sh）"
[ -f "$MANIFEST" ] || die "缺少 $MANIFEST"

# arch -> 交叉编译器前缀
cross_for() {
    case "$1" in
    aarch64) echo aarch64-linux-musl- ;;
    riscv64) echo riscv64-linux-musl- ;;
    x86_64) echo x86_64-linux-musl- ;;
    *) die "不支持的架构: $1" ;;
    esac
}

build_one() {
    arch="$1"
    cross="$(cross_for "$arch")"
    command -v "${cross}gcc" >/dev/null 2>&1 || die "找不到 ${cross}gcc"

    src="${BUSYBOX_SRC_DIR:-$ROOT/build/busybox/$arch}"
    if [ -z "${BUSYBOX_SRC_DIR:-}" ]; then
        info "[$arch] 解包"
        rm -rf "$src"
        mkdir -p "$src"
        tar -xjf "$TARBALL" -C "$src" --strip-components=1
    fi

    info "[$arch] defconfig + 白名单裁剪"
    make -C "$src" CROSS_COMPILE="$cross" defconfig >/dev/null 2>&1
    python3 "$GEN" "$src"

    info "[$arch] 编译（-j$JOBS）"
    # -no-pie 是硬要求：musl 交叉 gcc 默认按 PIE 链接，而 static-PIE 要在
    # 启动时靠 auxv 自举重定位 —— Avatar 的 auxv 还不完整，实测静态 PIE
    # busybox 一进用户态就 SIGSEGV（连 `busybox true` 都 139）。普通静态
    # 可执行文件没有这一步。
    if ! make -C "$src" CROSS_COMPILE="$cross" -j"$JOBS" \
        EXTRA_CFLAGS="-fno-pie" EXTRA_LDFLAGS="-no-pie" >"$src/build.log" 2>&1; then
        tail -20 "$src/build.log" >&2
        die "[$arch] 编译失败（完整日志 $src/build.log）"
    fi

    [ -f "$src/busybox" ] || die "[$arch] 没有生成 busybox"
    file "$src/busybox" | grep -q "static" || die "[$arch] 产物不是静态链接"

    cp "$src/busybox" "$ROOT/apps/busybox-$arch"
    n=$("$ROOT/apps/busybox-$arch" --list 2>/dev/null | wc -l || echo 0)
    info "[$arch] 完成：apps/busybox-$arch（$n 个 applet）"
}

if [ "$#" -eq 0 ]; then
    set -- aarch64 riscv64 x86_64
fi

for arch in "$@"; do
    build_one "$arch"
done

info "白名单见 apps/busybox.applets；支持矩阵见 docs/BUSYBOX.md"
info "在 guest 里验证：sh tools/busybox_smoke.sh"
