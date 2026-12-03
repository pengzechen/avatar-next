#!/bin/bash
# SPDX-License-Identifier: MIT
#
# tools/make_python_dev_overlay.sh — 生成 Alpine musl Python overlay
#
# 用法：
#   tools/make_python_dev_overlay.sh aarch64|riscv64|x86_64
#   PYTHON_DEV_ROOTFS=build/python-dev-aarch64 make PLATFORM=... rootfs
#
# 产物：build/python-dev-<arch>/{usr,lib}/...（/usr/bin/python3 + stdlib）
#
# 和 GCC overlay 一样用 Alpine v3.20 的 musl 原生包，不引入 glibc。
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
ARCH=${1:?usage: tools/make_python_dev_overlay.sh aarch64|riscv64|x86_64}
case "$ARCH" in
    aarch64|riscv64|x86_64) ;;
    *) echo "unsupported arch: $ARCH" >&2; exit 1 ;;
esac

ALPINE_BRANCH=${ALPINE_BRANCH:-v3.20}
APK_TOOLS_VER=${APK_TOOLS_VER:-2.14.13-r0}
APK_STATIC=${APK_STATIC:-/tmp/apk.static}
OUT=${OUT:-$ROOT/build/python-dev-$ARCH}

if [ -z "${PYTHON_DEV_FORCE:-}" ] && [ -x "$OUT/usr/bin/python3" ]; then
    echo "==> reusing existing Python overlay: $OUT"
    echo "    (PYTHON_DEV_FORCE=1 to rebuild)"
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

echo "==> installing Alpine musl python3 for $ARCH"
update_ok=0
for i in 1 2 3; do
    if "$APK_STATIC" --root "$OUT" --arch "$ARCH" --allow-untrusted -U update \
        >/tmp/python-dev-apk-update-$ARCH.log 2>&1; then
        update_ok=1
        break
    fi
    echo "    apk update failed (attempt $i/3), retrying..." >&2
    sleep 2
done
if [ "$update_ok" != 1 ]; then
    echo "ERROR: apk update failed; need network access to dl-cdn.alpinelinux.org" >&2
    tail -20 /tmp/python-dev-apk-update-$ARCH.log >&2
    exit 1
fi

add_ok=0
for i in 1 2 3; do
    if "$APK_STATIC" --root "$OUT" --arch "$ARCH" --allow-untrusted --no-scripts \
        add python3 >/tmp/python-dev-apk-add-$ARCH.log 2>&1; then
        add_ok=1
        break
    fi
    echo "    apk add failed (attempt $i/3), retrying..." >&2
    sleep 2
done
if [ "$add_ok" != 1 ]; then
    echo "ERROR: apk add failed, see /tmp/python-dev-apk-add-$ARCH.log" >&2
    tail -30 /tmp/python-dev-apk-add-$ARCH.log >&2
    exit 1
fi

rm -rf "$OUT/etc" "$OUT/var" "$OUT/lib/apk"
echo "==> Python overlay ready: $OUT"
du -sh "$OUT"
echo "    install with:"
echo "      PYTHON_DEV_ROOTFS=$OUT make PLATFORM=... rootfs"
