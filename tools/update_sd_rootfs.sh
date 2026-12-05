#!/bin/sh
# SPDX-License-Identifier: MIT
#
# tools/update_sd_rootfs.sh — 只更新已做好的 Avatar SD 卡（保留 p1/p3）
#
# 用法：
#   sudo tools/update_sd_rootfs.sh --device /dev/sda
#   sudo tools/update_sd_rootfs.sh --device /dev/sda \
#        --rootfs build/rk3588-aarch64/rootfs-aarch64.img
#
# 做的事：
#   1. p1 FAT：覆盖 boot.scr 和 kernel_aarch64.bin（不动 p1 分区表）
#   2. p2：dd 新的 rootfs 镜像，e2fsck + resize2fs 扩到分区大小
#   3. p3 保持不动
#
# ⚠️ 会清空 p2 上的 rootfs（包括用户文件）。

set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
DEV=
ROOTFS_IMG=${ROOTFS_IMG:-$ROOT/build/rk3588-aarch64/rootfs-aarch64.img}
BOOTSCR=${BOOTSCR:-$ROOT/build/rk3588-aarch64/boot.scr}
KERNEL=${KERNEL:-$ROOT/build/rk3588-aarch64/kernel_aarch64.bin}

while [ $# -gt 0 ]; do
    case "$1" in
    --device) DEV=${2:?}; shift 2 ;;
    --rootfs) ROOTFS_IMG=${2:?}; shift 2 ;;
    --kernel) KERNEL=${2:?}; shift 2 ;;
    --bootscr) BOOTSCR=${2:?}; shift 2 ;;
    -h|--help)
        sed -n '2,20p' "$0" | sed 's/^# \{0,1\}//'
        exit 0
        ;;
    *) echo "unknown argument: $1" >&2; exit 1 ;;
    esac
done

[ -n "$DEV" ] || { echo "usage: $0 --device /dev/sda" >&2; exit 1; }
[ -b "$DEV" ] || { echo "ERROR: $DEV is not a block device" >&2; exit 1; }
[ -f "$ROOTFS_IMG" ] || { echo "ERROR: rootfs image not found: $ROOTFS_IMG" >&2; exit 1; }
[ -f "$BOOTSCR" ] || { echo "ERROR: boot.scr not found: $BOOTSCR" >&2; exit 1; }
[ -f "$KERNEL" ] || { echo "ERROR: kernel not found: $KERNEL" >&2; exit 1; }

if [ "$(id -u)" -ne 0 ]; then
    exec sudo "$0" "$@"
fi

ROOT_SRC=$(findmnt -n -o SOURCE /)
ROOT_DISK=$(lsblk -no PKNAME "$ROOT_SRC" 2>/dev/null || true)
DEV_NAME=$(basename "$DEV")
if [ -n "$ROOT_DISK" ] && [ "$ROOT_DISK" = "$DEV_NAME" ]; then
    echo "ERROR: $DEV is the root disk; refusing" >&2
    exit 1
fi
case "$DEV_NAME" in
nvme*|loop*|dm-*) echo "ERROR: $DEV looks like a system disk; refusing" >&2; exit 1 ;;
esac

part()
{
    case "$DEV" in
    *[0-9]) echo "${DEV}p$1" ;;
    *) echo "${DEV}$1" ;;
    esac
}

P1=$(part 1)
P2=$(part 2)
[ -b "$P1" ] && [ -b "$P2" ] || { echo "ERROR: $P1/$P2 not found (card not prepared?)" >&2; exit 1; }

for mp in $(lsblk -ln -o MOUNTPOINT "$P1" "$P2" | grep -v '^$' || true); do
    umount "$mp"
done

# p1: 更新启动文件
BOOT_MP=$(mktemp -d /tmp/avatar-update-boot.XXXXXX)
mount "$P1" "$BOOT_MP"
cp -f "$BOOTSCR" "$BOOT_MP/boot.scr"
cp -f "$KERNEL" "$BOOT_MP/kernel_aarch64.bin"
sync
umount "$BOOT_MP"
rmdir "$BOOT_MP"

# p2: 写入新 rootfs，扩到分区大小
echo "writing rootfs image to $P2 ..."
dd if="$ROOTFS_IMG" of="$P2" bs=4M conv=fsync status=progress
e2fsck -f -y "$P2" >/dev/null 2>&1 || true
resize2fs "$P2" >/dev/null

sync
echo "=== done ==="
lsblk -o NAME,SIZE,FSTYPE,LABEL,MOUNTPOINTS "$DEV"
