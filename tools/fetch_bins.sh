#!/bin/bash
# fetch_bins.sh — 从 avatar-bins 的 Release 拉取二进制资产并校验 sha256
#
# 背景：rootfs 镜像 / guest 内核 / busybox 等二进制不再进代码仓库，
# 统一发布在 https://github.com/pengzechen/avatar-bins。
# 清单见 tools/bins.manifest：<sha256> <size> <repo 路径> <release 资产名>
#
# 用法：
#   tools/fetch_bins.sh                 # 从默认 release（bins-20261203）拉取
#   BINS_TAG=bins-YYYYMMDD tools/fetch_bins.sh
#   BINS_BASE_URL=<url> tools/fetch_bins.sh   # 自建镜像 / 本地目录
#   tools/fetch_bins.sh --check         # 只校验，不下载
#
# 已存在且 sha256 匹配的文件会跳过；下载先写 .part 再校验、最后改名，
# 中途失败不会留下半个文件冒充资产。

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
MANIFEST="$ROOT/tools/bins.manifest"
TAG="${BINS_TAG:-bins-20261203}"
BASE_URL="${BINS_BASE_URL:-https://github.com/pengzechen/avatar-bins/releases/download/$TAG}"
CHECK_ONLY=0
[ "${1:-}" = "--check" ] && CHECK_ONLY=1

[ -f "$MANIFEST" ] || { echo "ERROR: 缺少 $MANIFEST" >&2; exit 1; }

sha_of() { sha256sum "$1" | awk '{print $1}'; }
size_of() { stat -c %s "$1" 2>/dev/null || echo -1; }

ok=0; skip=0; fail=0
while read -r sha size path asset; do
    case "$sha" in ''|'#'*) continue ;; esac
    case "$path" in
        imgs/*|apps/*) ;;
        *) echo "ERROR: 清单里出现不允许的路径: $path" >&2; exit 1 ;;
    esac
    dst="$ROOT/$path"

    if [ -f "$dst" ] && [ "$(sha_of "$dst")" = "$sha" ]; then
        skip=$((skip + 1))
        continue
    fi
    if [ "$CHECK_ONLY" = 1 ]; then
        echo "缺失/损坏: $path"
        fail=$((fail + 1))
        continue
    fi

    echo "下载 $path  ←  $BASE_URL/$asset"
    mkdir -p "$(dirname "$dst")"
    # 大资产在 release 里是 gzip 过的（asset 以 .gz 结尾）：先下载压缩包，
    # 解压后再按清单里的 sha256（针对**解压后**的文件）校验。
    if [ "${asset%.gz}" != "$asset" ]; then
        if ! curl -fL --retry 3 --retry-delay 2 -o "$dst.part.gz" "$BASE_URL/$asset"; then
            rm -f "$dst.part.gz"
            echo "ERROR: 下载失败: $BASE_URL/$asset" >&2
            fail=$((fail + 1))
            continue
        fi
        if ! gzip -dc "$dst.part.gz" > "$dst.part"; then
            rm -f "$dst.part.gz" "$dst.part"
            echo "ERROR: 解压失败: $asset" >&2
            fail=$((fail + 1))
            continue
        fi
        rm -f "$dst.part.gz"
    else
        if ! curl -fL --retry 3 --retry-delay 2 -o "$dst.part" "$BASE_URL/$asset"; then
            rm -f "$dst.part"
            echo "ERROR: 下载失败: $BASE_URL/$asset" >&2
            fail=$((fail + 1))
            continue
        fi
    fi
    got=$(sha_of "$dst.part")
    if [ "$got" != "$sha" ]; then
        rm -f "$dst.part"
        echo "ERROR: sha256 不匹配: $path (期望 ${sha:0:16}… 实际 ${got:0:16}…)" >&2
        fail=$((fail + 1))
        continue
    fi
    mv -f "$dst.part" "$dst"
    # apps/ 下的工具（busybox/dropbear/nginx）需要可执行位；GitHub 资产不保留
    # 文件 mode，下载后必须补上。
    case "$path" in
        apps/*) chmod +x "$dst" ;;
    esac
    ok=$((ok + 1))
done < "$MANIFEST"

echo "=== fetch_bins: 下载 $ok / 跳过 $skip / 失败 $fail ==="
[ "$fail" -eq 0 ]
