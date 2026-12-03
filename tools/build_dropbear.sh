#!/bin/bash
# 交叉编译 dropbearmulti-<arch>，并打上 pty bidir 补丁。
# 用法: tools/build_dropbear.sh aarch64|riscv64|x86_64
# 需要 apps/dropbear-2024.86/ 源码树（vendored，未入库）与对应 musl 工具链。
set -euo pipefail
ARCH=${1:?usage: $0 aarch64|riscv64|x86_64}
ROOT=$(cd "$(dirname "$0")/.." && pwd)
SRC=${DROPBEAR_SRC:-$ROOT/apps/dropbear-2024.86}
case "$ARCH" in
    aarch64) HOST=aarch64-linux-musl; CC=aarch64-linux-musl-gcc ;;
    riscv64) HOST=riscv64-linux-musl; CC=riscv64-linux-musl-gcc ;;
    x86_64)  HOST=x86_64-linux-musl;  CC=x86_64-linux-musl-gcc ;;
    *) echo "unsupported arch: $ARCH" >&2; exit 1 ;;
esac
[ -d "$SRC" ] || { echo "missing $SRC (vendored dropbear source)" >&2; exit 1; }
BUILD=$(mktemp -d /tmp/dropbear-build-XXXXXX)
trap 'rm -rf "$BUILD"' EXIT
cp -a "$SRC"/. "$BUILD"/
rm -f "$BUILD"/dropbearmulti* 
cd "$BUILD"
make distclean >/dev/null 2>&1 || true
patch -p1 < "$ROOT/tools/patches/dropbear-pty-bidir.patch"
./configure --host="$HOST" CC="$CC" --enable-static --enable-bundled-libtom \
    --disable-syslog --disable-utmp --disable-utmpx --disable-wtmp --disable-wtmpx \
    --disable-pam --disable-zlib --disable-lastlog --disable-harden \
    'CFLAGS=-Os -static' LDFLAGS=-static >/dev/null
make -j"$(nproc)" PROGRAMS="dropbear dbclient dropbearkey dropbearconvert" MULTI=1 >/dev/null
install -m 0755 dropbearmulti "$ROOT/apps/dropbear-2024.86/dropbearmulti-$ARCH"
echo "built apps/dropbear-2024.86/dropbearmulti-$ARCH"
