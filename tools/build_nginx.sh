#!/bin/bash
# SPDX-License-Identifier: MIT
#
# tools/build_nginx.sh — 为 Avatar OS 交叉编译静态 musl nginx
#
# 用法：
#   tools/build_nginx.sh aarch64|riscv64|x86_64
#
# 可选环境变量：
#   NGINX_SRC=/path/to/nginx-1.26.3   已有的源码目录（不填则用 /tmp 下的
#                                      nginx-1.26.3.tar.gz，缺失时自动下载）
#   NGINX_VERSION=1.26.3
#
# 产物：apps/nginx-<arch>（rootfs 的 make_rootfs.sh 会自动装到 /bin/nginx）
#
# 交叉编译的两个关键点（都是 configure 会尝试“运行”测试程序导致的）：
#   1. auto/cc/name 的 ngx_feature_run=yes → no：只编译探测程序，不执行；
#   2. auto/types/sizeof 会执行 sizeof 测试程序，交叉时无法运行 → 直接按
#      LP64 硬编码（int=4，其余=8）。
# 另外去掉 NGX_HAVE_EVENTFD：musl 只提供 eventfd2，nginx 的旧 eventfd
# 检测会生成 SYS_eventfd 引用。
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
ARCH=${1:?usage: tools/build_nginx.sh aarch64|riscv64|x86_64}
NGINX_VERSION=${NGINX_VERSION:-1.26.3}

case "$ARCH" in
    aarch64) CC=${CC:-aarch64-linux-musl-gcc} ;;
    riscv64) CC=${CC:-riscv64-linux-musl-gcc} ;;
    x86_64)  CC=${CC:-x86_64-linux-musl-gcc} ;;
    *) echo "unsupported arch: $ARCH" >&2; exit 1 ;;
esac
command -v "$CC" >/dev/null || { echo "missing toolchain: $CC" >&2; exit 1; }

SRC=${NGINX_SRC:-}
# 和 dropbear 一样：优先用仓库里的 vendored 源码树（本地存在、.gitignore 忽略）
if [ -z "$SRC" ] && [ -d "$ROOT/apps/nginx-$NGINX_VERSION" ]; then
    SRC="$ROOT/apps/nginx-$NGINX_VERSION"
fi
if [ -z "$SRC" ]; then
    TARBALL=/tmp/nginx-$NGINX_VERSION.tar.gz
    if [ ! -f "$TARBALL" ]; then
        echo "==> downloading nginx $NGINX_VERSION"
        curl -fL --max-time 120 -o "$TARBALL" \
            "https://nginx.org/download/nginx-$NGINX_VERSION.tar.gz"
    fi
    SRC=$(mktemp -d /tmp/avatar-nginx-src-XXXXXX)
    tar xzf "$TARBALL" -C "$SRC" --strip-components=1
fi
echo "==> nginx source: $SRC"
[ -f "$SRC/configure" ] && [ -d "$SRC/auto" ] || { echo "not an nginx source tree: $SRC" >&2; exit 1; }

BUILD=$(mktemp -d /tmp/avatar-nginx-build-$ARCH-XXXXXX)
trap 'rm -rf "$BUILD"' EXIT
cp -a "$SRC"/. "$BUILD"/
cd "$BUILD"

# 1) configure 只编译、不运行探测程序
sed -i 's/ngx_feature_run=yes/ngx_feature_run=no/' auto/cc/name

# 2) sizeof 探测不能执行交叉二进制 → LP64 硬编码
python3 - <<'PY'
from pathlib import Path
p = Path('auto/types/sizeof')
s = p.read_text()
s = s.replace('if [ -x $NGX_AUTOTEST ]; then', 'if false; then')
s = s.replace('case $ngx_size in',
              'ngx_size=8\nif [ "$ngx_type" = "int" ]; then ngx_size=4; fi\n\ncase $ngx_size in')
p.write_text(s)
PY

# 3) 配置：无 PCRE/zlib/OpenSSL，静态 PIE，epoll 事件模型
CC=$CC ./configure \
    --prefix=/etc/nginx \
    --sbin-path=/bin/nginx \
    --conf-path=/etc/nginx/nginx.conf \
    --error-log-path=/tmp/nginx-error.log \
    --pid-path=/tmp/nginx.pid \
    --lock-path=/tmp/nginx.lock \
    --http-log-path=/tmp/nginx-access.log \
    --with-cc="$CC" \
    --with-cc-opt='-static -fPIE' \
    --with-ld-opt='-static -pie' \
    --without-pcre \
    --without-http_rewrite_module \
    --without-http_gzip_module \
    --without-http_ssi_module \
    --without-http_userid_module \
    --without-http_auth_basic_module \
    --without-http_autoindex_module \
    --without-http_geo_module \
    --without-http_map_module \
    --without-http_split_clients_module \
    --without-http_referer_module \
    --without-http_proxy_module \
    --without-http_fastcgi_module \
    --without-http_uwsgi_module \
    --without-http_scgi_module \
    --without-http_memcached_module \
    --without-http_limit_conn_module \
    --without-http_limit_req_module \
    --without-http_empty_gif_module \
    --without-http_browser_module \
    --without-http_upstream_hash_module \
    --without-http_upstream_ip_hash_module \
    --without-http_upstream_least_conn_module \
    --without-http_upstream_random_module \
    --without-http_upstream_keepalive_module \
    --without-http_upstream_zone_module \
    --without-mail_pop3_module \
    --without-mail_imap_module \
    --without-mail_smtp_module \
    > /tmp/nginx-configure-$ARCH.log 2>&1

# 4) 去掉 musl 不兼容的 eventfd 和 configure 的测试桩
python3 - <<'PY'
import re
from pathlib import Path
p = Path('objs/ngx_auto_config.h')
s = p.read_text()
s = re.sub(r'^#define NGX_TEST_BUILD_EPOLL\s+1\s*$', '', s, flags=re.M)
s = re.sub(r'^#define NGX_HAVE_EVENTFD\s+1\s*$', '', s, flags=re.M)
if '#define NGX_HAVE_MAP_ANON' not in s:
    s += '\n#define NGX_HAVE_MAP_ANON 1\n'
p.write_text(s)
PY

make -j"$(nproc)" > /tmp/nginx-make-$ARCH.log 2>&1
install -m 0755 objs/nginx "$ROOT/apps/nginx-$ARCH"
echo "built apps/nginx-$ARCH"
