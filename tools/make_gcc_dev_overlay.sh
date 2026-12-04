#!/bin/bash
# SPDX-License-Identifier: MIT
#
# tools/make_gcc_dev_overlay.sh — 生成 Alpine musl GCC/G++ 开发 overlay
#
# 用法：
#   tools/make_gcc_dev_overlay.sh aarch64|riscv64|x86_64
#   GCC_DEV_ROOTFS=build/gcc-dev-aarch64 make PLATFORM=... rootfs
#
# 产物：build/gcc-dev-<arch>/{usr,lib}/...
#
# 为什么用 Alpine 包：Alpine 的 GCC/binutils 是 musl 原生构建，正好满足
# “不要 glibc”的要求；在 host 上交叉安装（apk --arch）不需要在 guest 里
# 跑任何构建。overlay 只合并 /usr 和 /lib，不碰 Avatar 的 /etc、/bin。
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
ARCH=${1:?usage: tools/make_gcc_dev_overlay.sh aarch64|riscv64|x86_64}
case "$ARCH" in
    aarch64|riscv64|x86_64) ;;
    *) echo "unsupported arch: $ARCH" >&2; exit 1 ;;
esac

ALPINE_BRANCH=${ALPINE_BRANCH:-v3.20}
APK_TOOLS_VER=${APK_TOOLS_VER:-2.14.13-r0}
APK_STATIC=${APK_STATIC:-/tmp/apk.static}
OUT=${OUT:-$ROOT/build/gcc-dev-$ARCH}
GCC_PKGS="gcc g++ musl-dev binutils make linux-headers"
PKG_STAMP="$OUT/.avatar-pkgs"

# 已生成过就直接复用：rootfs 构建是离线的常见场景，不应该每次 make 都
# 依赖 dl-cdn.alpinelinux.org。需要强制重拉时 GCC_DEV_FORCE=1。
# 包列表写在 .avatar-pkgs 里：列表变化（例如加 linux-headers）时自动
# 重建，避免"rootfs 重建了但 overlay 还是旧包集"的坑。
if [ -z "${GCC_DEV_FORCE:-}" ] && [ -x "$OUT/usr/bin/gcc" ] && [ -x "$OUT/usr/bin/g++" ] && [ -x "$OUT/usr/bin/ld" ] && [ -f "$PKG_STAMP" ] && [ "$(cat "$PKG_STAMP")" = "$GCC_PKGS" ]; then
    echo "==> reusing existing GCC overlay: $OUT"
    echo "    (GCC_DEV_FORCE=1 to rebuild)"
    exit 0
fi

if [ ! -x "$APK_STATIC" ]; then
    tmp=$(mktemp -d /tmp/apk-tools-XXXXXX)
    echo "==> downloading apk-tools-static $APK_TOOLS_VER"
    curl -fL --max-time 120 -o "$tmp/apk.apk" \
        "https://dl-cdn.alpinelinux.org/alpine/$ALPINE_BRANCH/main/x86_64/apk-tools-static-$APK_TOOLS_VER.apk"
    tar -xzf "$tmp/apk.apk" -C "$tmp" sbin/apk.static
    install -m 0755 "$tmp/sbin/apk.static" "$APK_STATIC"
    rm -rf "$tmp"
fi

rm -rf "$OUT"
mkdir -p "$OUT"/{etc/apk,lib/apk/db,var/cache/apk}
printf '%s\n' \
    "https://dl-cdn.alpinelinux.org/alpine/$ALPINE_BRANCH/main" \
    "https://dl-cdn.alpinelinux.org/alpine/$ALPINE_BRANCH/community" \
    > "$OUT/etc/apk/repositories"
: > "$OUT/etc/apk/world"
: > "$OUT/lib/apk/db/installed"
: > "$OUT/lib/apk/db/lock"
: > "$OUT/lib/apk/db/scripts.tar"

echo "==> installing Alpine musl gcc/g++/binutils/make for $ARCH"
update_ok=0
for i in 1 2 3; do
    if "$APK_STATIC" --root "$OUT" --arch "$ARCH" --allow-untrusted -U update \
        >/tmp/gcc-dev-apk-update-$ARCH.log 2>&1; then
        update_ok=1
        break
    fi
    echo "    apk update failed (attempt $i/3), retrying..." >&2
    sleep 2
done
if [ "$update_ok" != 1 ]; then
    echo "ERROR: apk update failed; need network access to dl-cdn.alpinelinux.org" >&2
    tail -20 /tmp/gcc-dev-apk-update-$ARCH.log >&2
    exit 1
fi

# --no-scripts：跨架构安装，不能真的 chroot 进去跑 post-install
add_ok=0
for i in 1 2 3; do
    if "$APK_STATIC" --root "$OUT" --arch "$ARCH" --allow-untrusted --no-scripts \
        add $GCC_PKGS >/tmp/gcc-dev-apk-add-$ARCH.log 2>&1; then
        add_ok=1
        break
    fi
    echo "    apk add failed (attempt $i/3), retrying..." >&2
    sleep 2
done
if [ "$add_ok" != 1 ]; then
    echo "ERROR: apk add failed, see /tmp/gcc-dev-apk-add-$ARCH.log" >&2
    tail -30 /tmp/gcc-dev-apk-add-$ARCH.log >&2
    exit 1
fi
printf '%s\n' "$GCC_PKGS" > "$PKG_STAMP"

# 只保留运行/编译需要的 usr 和 lib；/etc、/var 由 Avatar 自己的 rootfs 提供
rm -rf "$OUT/etc" "$OUT/var" "$OUT/lib/apk"
echo "==> overlay ready: $OUT"
du -sh "$OUT" "$OUT/usr/bin/gcc" "$OUT/usr/lib/gcc"
echo "    install with:"
echo "      GCC_DEV_ROOTFS=$OUT make PLATFORM=... rootfs"
