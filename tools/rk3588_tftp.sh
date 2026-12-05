#!/bin/sh
# SPDX-License-Identifier: MIT
#
# tools/rk3588_tftp.sh — 给 RK3588 板子提供 TFTP 启动服务
#
# 做两件事：
#   1. 把宿主机连板子的网口配成 192.168.100.1/24（板子是 192.168.100.2）；
#   2. 以 build/<platform>/ 为根目录启动 tools/tftp-server.py。
#
# 用法：
#   tools/rk3588_tftp.sh
#   tools/rk3588_tftp.sh --no-net          # 网口已经配好，只起服务
#   RK3588_IFACE=enx... tools/rk3588_tftp.sh
#
# 前提：先编出 build/rk3588-aarch64/{kernel_aarch64.bin,rootfs-aarch64.img}
#   make PLATFORM=rk3588-aarch64 kernel rootfs LOG=info SMP=8 -j$(nproc)

set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
IFACE=${RK3588_IFACE:-enx207bd2d4d4e9}
HOST_IP=${RK3588_HOST_IP:-192.168.100.1}
TFTP_ROOT=${RK3588_TFTP_ROOT:-$ROOT/build/rk3588-aarch64}
CONFIG_NET=1

while [ $# -gt 0 ]; do
    case "$1" in
    --iface) IFACE=${2:?}; shift 2 ;;
    --ip) HOST_IP=${2:?}; shift 2 ;;
    --root) TFTP_ROOT=${2:?}; shift 2 ;;
    --no-net) CONFIG_NET=0; shift ;;
    -h|--help)
        sed -n '2,20p' "$0" | sed 's/^# \{0,1\}//'
        exit 0
        ;;
    *) echo "unknown argument: $1" >&2; exit 1 ;;
    esac
done

[ -d "$TFTP_ROOT" ] || { echo "ERROR: TFTP root not found: $TFTP_ROOT" >&2; exit 1; }
[ -f "$TFTP_ROOT/kernel_aarch64.bin" ] || echo "WARN: $TFTP_ROOT/kernel_aarch64.bin missing" >&2
[ -f "$TFTP_ROOT/rootfs-aarch64.img" ] || echo "WARN: $TFTP_ROOT/rootfs-aarch64.img missing" >&2

SUDO=
if [ "$(id -u)" -ne 0 ]; then
    SUDO=sudo
fi

if [ "$CONFIG_NET" = 1 ]; then
    $SUDO ip link set "$IFACE" up
    $SUDO ip addr replace "$HOST_IP/24" dev "$IFACE"
    echo "host: $IFACE $HOST_IP/24"
fi

echo "tftp: $TFTP_ROOT"
exec $SUDO python3 -u "$ROOT/tools/tftp-server.py" --root "$TFTP_ROOT" --iface "$IFACE"
