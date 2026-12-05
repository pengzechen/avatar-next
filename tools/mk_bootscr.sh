#!/bin/sh
# SPDX-License-Identifier: MIT
#
# tools/mk_bootscr.sh — 把 platforms/<platform>/boot.cmd 编译成 U-Boot 脚本
#
# 用法：
#   tools/mk_bootscr.sh [--platform rk3588-aarch64] [-o boot.scr] [--install DIR]
#
#   --install DIR   把编译好的 boot.scr 复制到 DIR（SD 卡启动分区挂载点）。
#                   目录里已有的 boot.scr 第一次会被保存为 boot.scr.orig。
#
# RK3588 的 U-Boot bootcmd 是 `bootflow scan -lb`，boot_targets 第一个是
# mmc1（SD）。把 boot.scr 放到 SD 启动分区根目录即可在上电后自动执行。

set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
PLATFORM=rk3588-aarch64
OUT=
INSTALL=

usage()
{
    sed -n '2,17p' "$0" | sed 's/^# \{0,1\}//'
    exit 1
}

while [ $# -gt 0 ]; do
    case "$1" in
    --platform) PLATFORM=${2:?}; shift 2 ;;
    -o|--output) OUT=${2:?}; shift 2 ;;
    --install) INSTALL=${2:?}; shift 2 ;;
    -h|--help) usage ;;
    *) echo "unknown argument: $1" >&2; usage ;;
    esac
done

SRC="$ROOT/platforms/$PLATFORM/boot.cmd"
[ -f "$SRC" ] || { echo "ERROR: $SRC not found" >&2; exit 1; }

if [ -z "$OUT" ]; then
    OUT="$ROOT/build/$PLATFORM/boot.scr"
fi
mkdir -p "$(dirname -- "$OUT")"

command -v mkimage >/dev/null 2>&1 || {
    echo "ERROR: mkimage not found (install u-boot-tools)" >&2
    exit 1
}

mkimage -C none -A arm -T script -d "$SRC" "$OUT" >/dev/null
echo "boot.scr: $OUT ($(wc -c <"$OUT") bytes)"

if [ -n "$INSTALL" ]; then
    [ -d "$INSTALL" ] || { echo "ERROR: $INSTALL is not a directory" >&2; exit 1; }
    if [ ! -w "$INSTALL" ]; then
        echo "ERROR: $INSTALL is not writable (root-owned mount?)" >&2
        echo "       run manually: sudo cp $OUT $INSTALL/boot.scr" >&2
        exit 1
    fi
    if [ -f "$INSTALL/boot.scr" ] && [ ! -f "$INSTALL/boot.scr.orig" ]; then
        cp -f "$INSTALL/boot.scr" "$INSTALL/boot.scr.orig"
        echo "backup:   $INSTALL/boot.scr.orig"
    fi
    cp -f "$OUT" "$INSTALL/boot.scr"
    sync
    echo "installed: $INSTALL/boot.scr"
fi
