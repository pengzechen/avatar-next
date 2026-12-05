#!/bin/bash
# SPDX-License-Identifier: MIT
#
# tools/apk_local_install.sh — 用 IPv4 下载 Alpine 包，再离线安装
#
# 背景：某些开发机的 IPv6 到 dl-cdn.alpinelinux.org 是黑洞。apk.static 会
# 优先连 IPv6，卡在下载大包(实测 gcc 44 MiB)上，而且 apk 本身没有网络超时，
# 于是一个 `make rootfs` 会无限期停住。这里不依赖 apk 的网络栈：
#
#   1. `curl -4` 下载 main/community 的 APKINDEX，写成本地 file:// 仓库；
#   2. `apk update` 只读本地索引（不再碰 IPv6）；
#   3. `apk add --simulate` 只做依赖解析，不下载包；
#   4. 从输出里取出完整包集，逐个 `curl -4` 下载；
#   5. `apk add --no-network` 从本地 .apk 文件安装。
#
# 用法: tools/apk_local_install.sh <arch> <root> <pkg>...
# 环境: APK_STATIC（默认 /tmp/apk.static）、ALPINE_BRANCH（默认 v3.20）
set -euo pipefail

ARCH=${1:?usage: apk_local_install.sh <arch> <root> <pkg>...}
ROOT=${2:?usage: apk_local_install.sh <arch> <root> <pkg>...}
shift 2

APK_STATIC=${APK_STATIC:-/tmp/apk.static}
ALPINE_BRANCH=${ALPINE_BRANCH:-v3.20}
BASE="https://dl-cdn.alpinelinux.org/alpine/$ALPINE_BRANCH"

# ── 索引也走 IPv4：apk 的 update 会优先连 IPv6，riscv64 的索引没有缓存时
#    会卡在 fetch APKINDEX 上（实测两个 apk 进程都 ESTAB 到 [2a04:...]:443）。
#    这里把 main/community 的 APKINDEX 下载到本地，repositories 指到 file://，
#    后续 apk update 完全不碰网络。
REPO_DIR="$ROOT/var/cache/apk/local-repo"
rm -rf "$REPO_DIR"
for repo in main community; do
    mkdir -p "$REPO_DIR/$repo/$ARCH"
    if ! curl -4 -fL --retry 3 --retry-delay 2 --max-time 300 \
            -o "$REPO_DIR/$repo/$ARCH/APKINDEX.tar.gz" \
            "$BASE/$repo/$ARCH/APKINDEX.tar.gz"; then
        echo "ERROR: 下载 APKINDEX 失败: $repo/$ARCH" >&2
        exit 1
    fi
done
mkdir -p "$ROOT/etc/apk"
printf 'file://%s\nfile://%s\n' "$REPO_DIR/main" "$REPO_DIR/community" \
    > "$ROOT/etc/apk/repositories"
if ! "$APK_STATIC" --root "$ROOT" --arch "$ARCH" --allow-untrusted -U update \
        >/tmp/apk-local-update-$ARCH.log 2>&1; then
    echo "ERROR: 本地 APKINDEX update 失败，见 /tmp/apk-local-update-$ARCH.log" >&2
    tail -20 /tmp/apk-local-update-$ARCH.log >&2
    exit 1
fi

SIM=$(mktemp)
trap 'rm -f "$SIM"' EXIT

if ! "$APK_STATIC" --root "$ROOT" --arch "$ARCH" --allow-untrusted \
        add --simulate "$@" >"$SIM" 2>&1; then
    echo "ERROR: apk 依赖解析失败:" >&2
    tail -40 "$SIM" >&2
    exit 1
fi

# 输出形如 `(15/19) Installing gcc (13.2.1_git20240309-r1)`。
# 包文件名就是 `name-version.apk`，直接拼出来即可。
PKGS=$(sed -n 's/.*Installing \(.*\) (\(.*\))$/\1-\2/p' "$SIM")
if [ -z "$PKGS" ]; then
    echo "ERROR: 无法从 apk --simulate 输出解析包列表" >&2
    cat "$SIM" >&2
    exit 1
fi

DIR="$ROOT/var/cache/apk/local"
rm -rf "$DIR"
mkdir -p "$DIR"

for p in $PKGS; do
    ok=0
    for repo in main community; do
        if curl -4 -fL --retry 3 --retry-delay 2 --max-time 300 \
                -o "$DIR/$p.apk" "$BASE/$repo/$ARCH/$p.apk"; then
            ok=1
            break
        fi
    done
    if [ "$ok" != 1 ]; then
        echo "ERROR: 下载失败: $p（main/community 都没有）" >&2
        exit 1
    fi
done

# --no-network：所有依赖包都已作为本地文件参数传进来，不允许 apk 再碰网络。
# --no-scripts：跨架构安装，不能 chroot 进去跑 post-install。
"$APK_STATIC" --root "$ROOT" --arch "$ARCH" --allow-untrusted --no-scripts \
    --no-network add "$DIR"/*.apk
