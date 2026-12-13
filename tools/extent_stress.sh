#!/bin/bash
# extent_stress.sh — ext4 extent 树压力测试 + e2fsck 独立裁判
#
# 背景：src/ext4_extent.c 是按公开 on-disk 格式干净室重写的（上游是 GPL）。
# 深树路径（叶子分裂 / 根长高 / 截断回缩）曾经只验证过顺序写，压力测试抓到
# 过 4 个真 bug（节点没标 UPTODATE、校验和没带 uuid/ino/gen 种子、旧节点
# 改完没标脏、截断后空节点不回收）。这个脚本就是那条路径的回归门禁。
#
# 用法：
#   tools/extent_stress.sh                 # 默认 1400 轮，8 个文件交错写 + 混合操作
#   ROUNDS=400 tools/extent_stress.sh      # 只跑到叶子分裂（depth 1）
#   MODE=0 tools/extent_stress.sh          # 只写不截断
#   MODE=1 tools/extent_stress.sh          # 写 + 整文件截断到 0
#   KEEP=1 tools/extent_stress.sh          # 保留临时镜像（失败时自动保留）
#
# 判定：
#   1) e2fsck -fy（临时镜像，允许修复 superblock 计数/journal）
#   2) e2fsck -fn 必须 exit 0
#   3) -fy 日志里不能出现 extent 结构性错误（"end of extent exceeds"、
#      "checksum does not match"、"Failed to iterate"、"No 'down' extent"、
#      "i_blocks is ... should be"）。
#      "could be narrower/shorter. Optimize?" 是优化建议，不算错误。
#
# 注意：目前只支持 x86_64 平台（QEMU microvm + KVM）。aarch64/riscv64 的
# 启动参数不同，需要时照 run-net 的 flags 扩。

set -u
cd "$(dirname "$0")/.."

PLATFORM=${PLATFORM:-qemu-virt-x86_64}
PORT=${PORT:-2324}
ROUNDS=${ROUNDS:-1400}
MODE=${MODE:-2}
KEEP=${KEEP:-0}
QEMU=${QEMU:-qemu-system-x86_64}

case "$PLATFORM" in
    qemu-virt-x86_64) ;;
    *) echo "extent_stress: 目前只支持 PLATFORM=qemu-virt-x86_64（当前 $PLATFORM）" >&2; exit 2 ;;
esac

KERNEL=build/$PLATFORM/kernel_x86_64.bin
ROOTFS=build/$PLATFORM/rootfs-x86_64.img
APPLET=tools/extent_stress.c

[ -f "$KERNEL" ] || { echo "缺少 $KERNEL：先 make PLATFORM=$PLATFORM kernel" >&2; exit 2; }
[ -f "$ROOTFS" ] || { echo "缺少 $ROOTFS：先 make PLATFORM=$PLATFORM rootfs" >&2; exit 2; }
[ -f "$APPLET" ] || { echo "缺少 $APPLET" >&2; exit 2; }
command -v "$QEMU" >/dev/null 2>&1 || { echo "缺少 $QEMU" >&2; exit 2; }

IMG=$(mktemp /tmp/extent-stress.XXXXXX.img) || exit 1
LOG=$(mktemp /tmp/extent-stress.XXXXXX.log) || exit 1
FIFO=$(mktemp -u /tmp/extent-stress.XXXXXX.fifo)
SSH_OPTS="-T -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o ConnectTimeout=2"
QPID=""

cleanup() {
    [ -n "$QPID" ] && kill "$QPID" 2>/dev/null
    for p in $(pgrep -f "qemu-system-x86_64 .*$IMG" 2>/dev/null); do kill "$p" 2>/dev/null; done
    rm -f "$FIFO"
    if [ "$KEEP" = "1" ] || [ "${FAILED:-0}" = "1" ]; then
        echo "[extent] 保留镜像：$IMG"
        echo "[extent] 保留日志：$LOG"
    else
        rm -f "$IMG" "$LOG"
    fi
}
trap cleanup EXIT INT TERM

echo "[extent] 镜像副本：$IMG"
cp --reflink=auto "$ROOTFS" "$IMG" || { echo "复制镜像失败" >&2; exit 1; }

mkfifo "$FIFO" || exit 1
(sleep 100000 > "$FIFO" 2>/dev/null &)

"$QEMU" -machine microvm -enable-kvm -cpu host -smp 8 -m 2G -nographic \
    -kernel "$KERNEL" \
    -netdev user,id=net0,net=192.168.7.0/24,host=192.168.7.2,hostfwd=tcp:127.0.0.1:$PORT-192.168.7.1:22 \
    -device virtio-net-device,netdev=net0,mac=52:54:00:12:34:90 \
    -drive file="$IMG",if=none,id=rootfs,format=raw,cache=unsafe \
    -device virtio-blk-device,drive=rootfs \
    < "$FIFO" > "$LOG" 2>&1 &
QPID=$!

echo "[extent] 等待 ssh (port $PORT)…"
UP=0
for _ in $(seq 1 60); do
    if ssh $SSH_OPTS -p "$PORT" root@127.0.0.1 'echo up' >/dev/null 2>&1; then UP=1; break; fi
    sleep 1
done
if [ "$UP" != 1 ]; then
    echo "[extent] FAIL: guest 没起来（日志 $LOG）" >&2
    FAILED=1
    exit 1
fi

echo "[extent] 运行：rounds=$ROUNDS mode=$MODE（0=只写 1=+截断0 2=+混合）"
ssh $SSH_OPTS -p "$PORT" root@127.0.0.1 'cat > /tmp/extent_stress.c' < "$APPLET" || { FAILED=1; exit 1; }
if ! ssh $SSH_OPTS -p "$PORT" root@127.0.0.1 "cc -O2 -o /tmp/extent_stress /tmp/extent_stress.c && /tmp/extent_stress $ROUNDS $MODE" > /tmp/extent-stress-run.out 2>&1; then
    echo "[extent] FAIL: guest 测试程序失败（/tmp/extent-stress-run.out）" >&2
    tail -5 /tmp/extent-stress-run.out >&2
    FAILED=1
    exit 1
fi
tail -3 /tmp/extent-stress-run.out

# 结束 QEMU：lwext4 没有 unmount 路径，掉电后靠 e2fsck 恢复 superblock 计数
kill "$QPID" 2>/dev/null
wait "$QPID" 2>/dev/null
QPID=""
sleep 1

echo "[extent] e2fsck -fy（临时副本）"
e2fsck -fy "$IMG" > "$LOG.fy" 2>&1
FIX_RC=$?

echo "[extent] e2fsck -fn（必须干净）"
e2fsck -fn "$IMG" > "$LOG.fn" 2>&1
CHECK_RC=$?

REAL_ERRORS=$(grep -cE "end of extent exceeds|checksum does not match|Failed to iterate|No 'down' extent|i_blocks is [0-9]+, should be|Clear inode" "$LOG.fy" 2>/dev/null || true)
HINTS=$(grep -cE "could be (narrower|shorter)" "$LOG.fy" 2>/dev/null || true)

echo "[extent] 结构树（f7，始终 1400 块）："
debugfs -R "ex /extent_test/f7" "$IMG" 2>/dev/null | awk 'NR==1 || $1=="0/" {print "  " $0}'

echo "[extent] e2fsck -fy rc=$FIX_RC（1=修了东西，正常）  -fn rc=$CHECK_RC  " \
     "结构性错误=$REAL_ERRORS  优化建议=$HINTS"

if [ "$CHECK_RC" -ne 0 ] || [ "$REAL_ERRORS" -ne 0 ]; then
    echo "[extent] FAIL（-fn 日志：$LOG.fn，-fy 日志：$LOG.fy）" >&2
    grep -E "end of extent exceeds|checksum does not match|Failed to iterate|i_blocks is|Clear inode" "$LOG.fy" | head -5 >&2
    FAILED=1
    exit 1
fi

echo "[extent] PASS"
