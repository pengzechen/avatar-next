#!/bin/sh
# SPDX-License-Identifier: MIT
#
# tools/check_lwext4_wraps.sh — 构建期防漏：内核第一方目标文件里对 lwext4
# 公开 API 的每一次调用，都必须在 LWEXT4_WRAP_SYMS 里，也就是链接期会被
# `-Wl,--wrap=<sym>` 改道到 fs/ext4/port/fs_lock.c 的 __wrap_<sym>，进去先
# 拿全局 fs 锁。
#
# 背景（2026-12）：aarch64 SMP 启动时，vfs.c 的 ext4_mount_open 里
# ext4_mode_set 没被 --wrap（mk/vendor.mk 与 fs_lock.c 两处列表都漏了），
# 于是 O_CREAT 建文件时写 mode 完全不受 fs 全局锁保护；另一个核正在
# ext4_fread 读 /busybox，两边并发改 bcache 的 LRU 红黑树，最后死在
# ext4_buf_lru_RB_REMOVE_COLOR（FAR=0x707）。漏一个符号不会报错，只是
# 没锁 —— 所以必须有这个机械检查，不能靠人肉 grep。
#
# 用法（由 mk/build.mk 的 check-lwext4-wrap 目标调用）：
#   LWEXT4_WRAP_SYMS='ext4_fopen ...' \
#   LWEXT4_OBJS='build/x/vendor/lwext4_*.o' \
#   FIRST_PARTY_OBJS='build/x/*.o ...' \
#   NM=aarch64-linux-musl-nm tools/check_lwext4_wraps.sh

set -eu

# comm 要求两份输入按同一规则排序。locale 的排序规则（LC_COLLATE）不是字节序：
# 实测同一批 lwext4 符号，LC_ALL=C / C.UTF-8 下 comm 正常，而 en_US.UTF-8 /
# zh_CN.UTF-8 下 sort 的输出会被 comm 判为「未排序」，脚本因 set -e 直接中止。
# 容器与 CI 默认是 C.UTF-8 所以平时不暴露，桌面机默认是语言 locale，一构建就挂。
# 固定成字节序，和 mk/sources.mk 的 `LC_ALL=C sort` 保持一致。
export LC_ALL=C

: "${LWEXT4_WRAP_SYMS:?LWEXT4_WRAP_SYMS is required}"
: "${LWEXT4_OBJS:?LWEXT4_OBJS is required}"
: "${FIRST_PARTY_OBJS:?FIRST_PARTY_OBJS is required}"
NM=${NM:-nm}

tmp=$(mktemp -d) || exit 1
trap 'rm -rf "$tmp"' EXIT INT TERM

# lwext4 自己的目标文件定义了哪些全局符号。这些才是“调用 lwext4”的候选集，
# 第一方代码里同名的 static helper（ext4_file_write 等）不算。
$NM -g --defined-only $LWEXT4_OBJS 2>/dev/null \
    | awk 'NF >= 3 { print $3 }' | sort -u > "$tmp/defined"

# 第一方目标文件引用的未定义符号。
: > "$tmp/undef"
for o in $FIRST_PARTY_OBJS; do
    $NM -u "$o" 2>/dev/null | awk '{ print $NF }'
done | sort -u > "$tmp/undef"

comm -12 "$tmp/defined" "$tmp/undef" > "$tmp/called"

missing=0
while IFS= read -r sym; do
    [ -n "$sym" ] || continue
    if ! printf '%s\n' $LWEXT4_WRAP_SYMS | grep -qx -- "$sym"; then
        if [ "$missing" -eq 0 ]; then
            echo "ERROR: 以下 lwext4 API 被第一方代码直接调用，但没有 --wrap 保护：" >&2
        fi
        missing=$((missing + 1))
        echo "  - $sym" >&2
        for o in $FIRST_PARTY_OBJS; do
            if $NM -u "$o" 2>/dev/null | awk '{ print $NF }' | grep -qx -- "$sym"; then
                echo "      $o" >&2
            fi
        done
    fi
done < "$tmp/called"

if [ "$missing" -ne 0 ]; then
    echo "" >&2
    echo "修法：把缺失符号同时加到下面两处（顺序/拼写必须一致）：" >&2
    echo "  1) mk/vendor.mk 的 LWEXT4_WRAP_SYMS" >&2
    echo "  2) fs/ext4/port/fs_lock.c 的 FS_WRAP(...) 表" >&2
    echo "只加一处 = 要么没锁，要么链接失败。" >&2
    exit 1
fi

exit 0
