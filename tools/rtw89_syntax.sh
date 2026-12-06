#!/bin/sh
# SPDX-License-Identifier: MIT
#
# tools/rtw89_syntax.sh — 用内核工具链对 rtw89 兼容层做语法检查
#
# 不链接、不生成 .o，只看 driver/wifi/rtw89/ 里的上游文件能否在
# rtw89_adapter/include 的 Linux 兼容层下解析通过。M1b 每补一个 shim，
# 就跑一遍这个脚本看还剩多少 error。
#
# 用法：
#   tools/rtw89_syntax.sh            # 汇总每个文件的 error 数
#   tools/rtw89_syntax.sh fw.c       # 只检查一个文件，打印完整错误

set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
CC=${CC:-aarch64-linux-musl-gcc}
# regd.c / sar.c 是法规/功率特性，FWDL/MAC 路径不需要，暂不纳入门禁
FILES=${*:-"cam.c chan.c coex.c core.c debug.c efuse.c fw.c mac.c pci.c phy.c ps.c \
rtw8852b.c rtw8852be.c rtw8852b_rfk.c rtw8852b_rfk_table.c rtw8852b_table.c ser.c"}

CFLAGS="-fsyntax-only -ffreestanding -fno-builtin -std=gnu11 -w"
CFLAGS="$CFLAGS -DARCH_AARCH64=1 -DLOG_LEVEL=3"
CFLAGS="$CFLAGS -I$ROOT/driver/wifi/rtw89_adapter/include"
CFLAGS="$CFLAGS -I$ROOT/driver/wifi/rtw89"
CFLAGS="$CFLAGS -I$ROOT/include -I$ROOT/include/libc"
CFLAGS="$CFLAGS -I$ROOT/driver -I$ROOT/kernel -I$ROOT/kernel/mm"

status=0
for f in $FILES; do
    out=$($CC $CFLAGS "$ROOT/driver/wifi/rtw89/$f" 2>&1)
    n=$(printf '%s\n' "$out" | grep -c 'error:')
    if [ "$n" -eq 0 ]; then
        printf '  %-12s OK\n' "$f"
    else
        printf '  %-12s %d error(s)\n' "$f" "$n"
        status=1
        if [ $# -eq 1 ]; then
            printf '%s\n' "$out" | grep 'error:' | head -40
        fi
    fi
done

exit $status
