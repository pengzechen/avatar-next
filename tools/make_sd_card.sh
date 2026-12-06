#!/bin/sh
# SPDX-License-Identifier: MIT
#
# tools/make_sd_card.sh — 把一张 SD 卡做成 Avatar OS 启动卡
#
# 布局（MBR）：
#   p1  512 MiB  FAT32   /boot.scr + kernel_aarch64.bin（TFTP 失败时的回退）
#   p2  8 GiB    ext4    Avatar rootfs（从 build/.../rootfs-aarch64.img
#                        dd 进去后 resize2fs 扩容）
#   p3  剩余      ext4    数据区（内核暂不自动挂载）
#
# 用法：
#   sudo tools/make_sd_card.sh --device /dev/sda --yes
#
# ⚠️ 会清空整张卡。脚本会先拒绝系统盘、拒绝已挂载的分区，并要求 --yes。

set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
DEV=
YES=0
ROOTFS_IMG=${ROOTFS_IMG:-$ROOT/build/rk3588-aarch64/rootfs-aarch64.img}
BOOTSCR=${BOOTSCR:-$ROOT/build/rk3588-aarch64/boot.scr}
KERNEL=${KERNEL:-$ROOT/build/rk3588-aarch64/kernel_aarch64.bin}
P1_MB=512
P2_MB=8192

usage()
{
    sed -n '2,22p' "$0" | sed 's/^# \{0,1\}//'
    exit 1
}

while [ $# -gt 0 ]; do
    case "$1" in
    --device) DEV=${2:?}; shift 2 ;;
    --rootfs) ROOTFS_IMG=${2:?}; shift 2 ;;
    --bootscr) BOOTSCR=${2:?}; shift 2 ;;
    --kernel) KERNEL=${2:?}; shift 2 ;;
    --yes) YES=1; shift ;;
    -h|--help) usage ;;
    *) echo "unknown argument: $1" >&2; usage ;;
    esac
done

[ -n "$DEV" ] || usage
[ -b "$DEV" ] || { echo "ERROR: $DEV is not a block device" >&2; exit 1; }
[ -f "$ROOTFS_IMG" ] || { echo "ERROR: rootfs image not found: $ROOTFS_IMG" >&2; exit 1; }
[ -f "$BOOTSCR" ] || { echo "ERROR: boot.scr not found: $BOOTSCR" >&2; exit 1; }
[ -f "$KERNEL" ] || { echo "ERROR: kernel not found: $KERNEL" >&2; exit 1; }

if [ "$(id -u)" -ne 0 ]; then
    exec sudo "$0" "$@"
fi

# ── 安全：不能是根盘 ─────────────────────────────────────────────────
ROOT_SRC=$(findmnt -n -o SOURCE /)
ROOT_DISK=$(lsblk -no PKNAME "$ROOT_SRC" 2>/dev/null || true)
DEV_NAME=$(basename "$DEV")
if [ -n "$ROOT_DISK" ] && [ "$ROOT_DISK" = "$DEV_NAME" ]; then
    echo "ERROR: $DEV is the root disk; refusing" >&2
    exit 1
fi
case "$DEV_NAME" in
nvme*|loop*|dm-*)
    echo "ERROR: $DEV looks like a system/virtual disk; refusing" >&2
    exit 1
    ;;
esac

CAP_MB=$(lsblk -bdno SIZE "$DEV" | awk '{print int($1/1048576)}')
if [ "$CAP_MB" -lt 10240 ]; then
    echo "ERROR: $DEV is only ${CAP_MB} MiB; need >= 10 GiB" >&2
    exit 1
fi

echo "device: $DEV (${CAP_MB} MiB)"
echo "rootfs: $ROOTFS_IMG ($(du -h "$ROOTFS_IMG" | cut -f1))"
echo "layout: p1=${P1_MB}M FAT, p2=${P2_MB}M ext4 rootfs, p3=rest data"

if [ "$YES" -ne 1 ]; then
    printf "This will ERASE %s. Type YES to continue: " "$DEV"
    read -r ans
    [ "$ans" = "YES" ] || exit 1
fi

# ── 卸载该盘所有分区 ─────────────────────────────────────────────────
for mp in $(lsblk -ln -o MOUNTPOINT "$DEV" | grep -v '^$' || true); do
    umount "$mp"
done

# ── 清 GPT/MBR 头和分区表 ───────────────────────────────────────────
wipefs -a "$DEV" >/dev/null
dd if=/dev/zero of="$DEV" bs=1M count=1 conv=fsync status=none
dd if=/dev/zero of="$DEV" bs=1M seek=$((CAP_MB - 1)) count=1 conv=fsync status=none

parted -s "$DEV" mklabel msdos
parted -s "$DEV" unit MiB mkpart primary fat32 1 "$((1 + P1_MB))"
parted -s "$DEV" unit MiB mkpart primary ext4 "$((1 + P1_MB))" "$((1 + P1_MB + P2_MB))"
parted -s "$DEV" unit MiB mkpart primary ext4 "$((1 + P1_MB + P2_MB))" 100%
parted -s "$DEV" set 1 boot on
partprobe "$DEV" 2>/dev/null || true
udevadm settle 2>/dev/null || true
sleep 1

part()
{
    case "$DEV" in
    *[0-9]) echo "${DEV}p$1" ;;
    *) echo "${DEV}$1" ;;
    esac
}

P1=$(part 1)
P2=$(part 2)
P3=$(part 3)

# ── p1 FAT + boot.scr/kernel ────────────────────────────────────────
mkfs.vfat -F 32 -n BOOT "$P1" >/dev/null
BOOT_MP=$(mktemp -d /tmp/avatar-boot.XXXXXX)
mount "$P1" "$BOOT_MP"
cp "$BOOTSCR" "$BOOT_MP/boot.scr"
cp "$KERNEL" "$BOOT_MP/kernel_aarch64.bin"

# WiFi station 配置：放在 FAT p1，插到 Windows 上可直接编辑。
# 驱动优先读 /boot/wifi.conf；这里生成模板，首次启动前填好即可。
cat >"$BOOT_MP/wifi.conf" <<'EOF'
# Avatar OS WiFi station config (read at boot by driver/wifi/station)
# ssid: 1..32 bytes; psk: 8..63 byte WPA2 passphrase.
# Windows Notepad can edit this file (CRLF/UTF-8 BOM are handled).
ssid=
psk=
EOF

sync
umount "$BOOT_MP"
rmdir "$BOOT_MP"

# ── p2: dd rootfs 镜像后扩容到分区大小 ──────────────────────────────
echo "writing rootfs image to $P2 ..."
dd if="$ROOTFS_IMG" of="$P2" bs=4M conv=fsync status=progress
e2fsck -f -y "$P2" >/dev/null 2>&1 || true
resize2fs "$P2" >/dev/null

# ── p3: 数据区 ──────────────────────────────────────────────────────
mkfs.ext4 -F -L data "$P3" >/dev/null

sync
echo "=== done ==="
lsblk -o NAME,SIZE,FSTYPE,LABEL,MOUNTPOINTS "$DEV"
blkid "$P1" "$P2" "$P3" || true
