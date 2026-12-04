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
PYTHON_PKGS="python3 python3-dev ca-certificates-bundle"
PKG_STAMP="$OUT/.avatar-pkgs"

if [ -z "${PYTHON_DEV_FORCE:-}" ] && [ -x "$OUT/usr/bin/python3" ] && [ -f "$PKG_STAMP" ] && [ "$(cat "$PKG_STAMP")" = "$PYTHON_PKGS" ]; then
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
        add $PYTHON_PKGS >/tmp/python-dev-apk-add-$ARCH.log 2>&1; then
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
printf '%s\n' "$PYTHON_PKGS" > "$PKG_STAMP"

# Alpine 的 python3 自带 ensurepip 的 pip wheel，但没有预装 pip；
# 另外 EXTERNALLY-MANAGED 会阻止系统级 pip install。这里直接解包 wheel
# 到 site-packages 并生成 pip/pip3 入口，省得首次 ensurepip 再跑一遍
# subprocess（它传的 -c 脚本还会撞上内核 argv 长度限制）。
PIP_WHL=$(ls "$OUT"/usr/lib/python3.12/ensurepip/_bundled/pip-*.whl 2>/dev/null | head -1 || true)
if [ -n "$PIP_WHL" ]; then
    SITE="$OUT/usr/lib/python3.12/site-packages"
    mkdir -p "$SITE"
    python3 - "$PIP_WHL" "$SITE" <<'PY'
import sys, zipfile
wheel, site = sys.argv[1], sys.argv[2]
with zipfile.ZipFile(wheel) as z:
    z.extractall(site)
PY
    rm -f "$OUT/usr/lib/python3.12/EXTERNALLY-MANAGED"
    cat > "$OUT/usr/bin/pip3" <<'SH'
#!/bin/sh
exec /usr/bin/python3 -m pip "$@"
SH
    chmod 755 "$OUT/usr/bin/pip3"
    ln -sf pip3 "$OUT/usr/bin/pip"
    find "$SITE" -name '__pycache__' -type d -prune -exec rm -rf {} + 2>/dev/null || true

    # pip 的 musllinux 标签检测会 subprocess.run([ld], stderr=PIPE)；
    # 本内核的 Python subprocess + PIPE 目前会 EBADF（见 Python 文档的已知
    # 限制），直接给 musl 版本，避免 pip install 在平台标签阶段失败。
    MUSL_PY="$SITE/pip/_vendor/packaging/_musllinux.py"
    if [ -f "$MUSL_PY" ]; then
        python3 - "$MUSL_PY" <<'PY'
import sys
from pathlib import Path
p = Path(sys.argv[1])
s = p.read_text()
s = s.replace('    sys_musl = _get_musl_version(sys.executable)',
              '    # Avatar: subprocess+pipe is currently broken; musl 1.2 is the base.\n'
              '    sys_musl = _MuslVersion(1, 2)')
p.write_text(s)
PY
    fi
    echo "  [pip $(PYTHONPATH="$SITE" python3 -c "import pip; print(pip.__version__)" 2>/dev/null || echo installed)]"
fi

# 保留 CA 证书（pip/ssl 访问 HTTPS 用），其余 Alpine /etc 不合并
rm -rf "$OUT/etc/apk" "$OUT/etc/periodic" "$OUT/var" "$OUT/lib/apk"
echo "==> Python overlay ready: $OUT"
du -sh "$OUT"
echo "    install with:"
echo "      PYTHON_DEV_ROOTFS=$OUT make PLATFORM=... rootfs"
