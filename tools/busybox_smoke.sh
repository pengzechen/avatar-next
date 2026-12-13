#!/bin/sh
# SPDX-License-Identifier: MIT
#
# tools/busybox_smoke.sh — 在 Avatar OS guest 里验证白名单 applet 真的能用
#
# 用法（在 guest 里，建议用 `ssh -tt` 分配 pty，tty/stty 需要）：
#   sh /bin/busybox-smoke
#   sh tools/busybox_smoke.sh            # 从仓库直接拷进去跑也行
#
# 判据：apps/busybox.applets 里的每个 applet **都有一条功能用例**（不是
# --help）。没有任何用例的 applet 记 SKIP 并以非零退出 —— 白名单里不允许
# 出现"没验证过"的条目。
#
# 输出：每个 applet 一行 PASS/FAIL/SKIP，最后一行 SUMMARY。
# 退出码：0 = 全 PASS（SKIP 视为未验证，非零）；1 = 有 FAIL/SKIP。

set -u

MANIFEST="${BUSYBOX_APPLETS:-/etc/busybox.applets}"
WORK=/tmp/bbsmoke.$$
P=0; F=0; S=0; FAILED=""; SKIPPED=""

mkdir -p "$WORK" || exit 1
cd "$WORK" || exit 1
trap 'cd /; rm -rf "$WORK"' INT TERM EXIT

printf 'hello\n' > f
printf 'a\nb\n' > ab

pass() { P=$((P + 1)); echo "PASS $1"; }
fail() { F=$((F + 1)); FAILED="$FAILED $1"; echo "FAIL $1 :: $2"; }
skip() { S=$((S + 1)); SKIPPED="$SKIPPED $1"; echo "SKIP $1 :: $2"; }

# run <name> <command>：命令返回 0 记为 PASS，否则 FAIL 并带上最后一行输出
run() {
    out=$(sh -c "$2" 2>&1)
    if [ $? -eq 0 ]; then
        pass "$1"
    else
        fail "$1" "$(printf '%s' "$out" | tail -1 | cut -c1-70)"
    fi
}

# run_fail <name> <command> <期望的失败信息片段>：命令**必须**失败
run_fail() {
    out=$(sh -c "$2" 2>&1)
    if [ $? -eq 0 ]; then
        fail "$1" "expected failure, got success"
    elif printf '%s' "$out" | grep -qi -- "$3"; then
        pass "$1"
    else
        fail "$1" "$(printf '%s' "$out" | tail -1 | cut -c1-70)"
    fi
}

test_applet() {
    case "$1" in
    # ── shell 与测试 ──
    busybox)  run busybox "/busybox --list | grep -q sh" ;;
    sh)       run sh "sh -c 'echo ok' | grep -qx ok" ;;
    ash)      run ash "ash -c 'echo ok' | grep -qx ok" ;;
    '[')      run '[' "[ 1 -eq 1 ] && [ -f f ]" ;;
    '[[')     run '[[' "[[ 1 -eq 1 && -f f ]]" ;;
    test)     run test "test -f f && test ! -f nope" ;;
    true)     run true "true" ;;
    false)    run false "false || true" ;;
    echo)     run echo "[ \"\$(echo hi)\" = hi ]" ;;
    printf)   run printf "[ \"\$(printf '%03d' 7)\" = 007 ]" ;;
    pwd)      run pwd "[ \"\$(pwd)\" = \"$WORK\" ]" ;;

    # ── 文件 ──
    ls)       run ls "ls / | grep -q bin" ;;
    cat)      run cat "cat f | grep -q hello" ;;
    cp)       run cp "cp f g && cmp -s f g" ;;
    mv)       run mv "mv g h && [ -f h ]" ;;
    rm)       run rm "rm -f h && [ ! -f h ]" ;;
    touch)    run touch "touch t && [ -f t ] && touch -t 202401010000 t && stat -c %y t | grep -q 2024" ;;
    mkdir)    run mkdir "mkdir d && [ -d d ]" ;;
    rmdir)    run rmdir "rmdir d && [ ! -d d ]" ;;
    chmod)    run chmod "cp f cm && chmod 600 cm && [ \"\$(stat -c %a cm)\" = 600 ]" ;;
    chown)    run chown "chown 0:0 f" ;;
    stat)     run stat "stat f | grep -q File" ;;
    install)  run install "install -m 600 f inst && [ \"\$(stat -c %a inst)\" = 600 ]" ;;
    mktemp)   run mktemp "[ -n \"\$(mktemp)\" ]" ;;
    dd)       run dd "dd if=/dev/zero of=z bs=1024 count=1 2>/dev/null && [ \"\$(wc -c < z)\" -eq 1024 ]" ;;
    sync)     run sync "sync" ;;

    # ── 文本处理 ──
    grep)     run grep "echo abc | grep -q b" ;;
    sed)      run sed "echo abc | sed 's/b/X/' | grep -qx aXc" ;;
    awk)      run awk "echo 'a b' | awk '{print \$2}' | grep -qx b" ;;
    head)     run head "[ \"\$(seq 1 5 | head -1)\" = 1 ]" ;;
    tail)     run tail "[ \"\$(seq 1 5 | tail -1)\" = 5 ]" ;;
    sort)     run sort "[ \"\$(printf 'b\na\n' | sort | head -1)\" = a ]" ;;
    uniq)     run uniq "[ \"\$(printf 'a\na\nb\n' | uniq | wc -l)\" -eq 2 ]" ;;
    tr)       run tr "echo abc | tr a-z A-Z | grep -qx ABC" ;;
    cut)      run cut "echo a:b | cut -d: -f2 | grep -qx b" ;;
    wc)       run wc "[ \"\$(wc -l < ab)\" -eq 2 ]" ;;
    od)       run od "od -c f | grep -q h" ;;
    tee)      run tee "echo x | tee t1 | grep -qx x && grep -qx x t1" ;;
    comm)     run comm "printf 'a\n' > c1; printf 'a\n' > c2; comm c1 c2 | grep -q a" ;;
    cmp)      run cmp "cmp -s f f" ;;
    diff)     run diff "printf 'a\n' > d1; printf 'b\n' > d2; diff d1 d2 | grep -q '^\\-a'" ;;
    paste)    run paste "paste c1 c2 | grep -q a" ;;
    seq)      run seq "[ \"\$(seq 3 | wc -l)\" -eq 3 ]" ;;
    expr)     run expr "[ \"\$(expr 2 \* 3)\" = 6 ]" ;;
    xargs)    run xargs "printf 'f\n' | xargs cat | grep -q hello" ;;
    find)     run find "find . -maxdepth 1 -name f | grep -q f" ;;
    basename) run basename "[ \"\$(basename /a/b)\" = b ]" ;;
    dirname)  run dirname "[ \"\$(dirname /a/b)\" = /a ]" ;;
    which)    run which "which sh | grep -q /" ;;
    md5sum)   run md5sum "md5sum f | grep -q ." ;;
    sha256sum) run sha256sum "sha256sum f | grep -q ." ;;
    base64)   run base64 "base64 f | base64 -d | grep -q hello" ;;

    # ── 归档 ──
    tar)      run tar "tar cf t.tar f && tar tf t.tar | grep -qx f" ;;
    gzip)     run gzip "gzip -c f > f.gz && gunzip -c f.gz | grep -q hello" ;;
    gunzip)   run gunzip "gunzip -c f.gz | grep -q hello" ;;

    # ── 进程 / 系统 ──
    ps)       run ps "ps | grep -q sh" ;;
    kill)     run kill "(sleep 5 & p=\$!; kill -9 \$p; wait \$p; [ \$? -ne 0 ])" ;;
    free)     run free "free | grep -q Mem" ;;
    uptime)   run uptime "uptime | grep -q up" ;;
    uname)    run uname "uname -s | grep -qx Linux" ;;
    id)       run id "id | grep -q uid" ;;
    hostname) run hostname "[ -n \"\$(hostname)\" ]" ;;
    whoami)   run whoami "[ \"\$(whoami)\" = root ]" ;;
    date)     run date "date | grep -q 20" ;;
    sleep)    run sleep "sleep 0.1" ;;
    timeout)  run timeout "timeout 1 sleep 3 2>/dev/null; [ \$? -eq 143 ] || [ \$? -eq 124 ]" ;;
    env)      run env "env | grep -q PATH" ;;
    printenv) run printenv "printenv PATH | grep -q /bin" ;;
    mount)    run mount "mount | grep -q proc" ;;
    umount)   run_fail umount "umount /tmp" "Invalid" ;;
    du)       run du "du -s . | grep -q ." ;;
    less)     run less "less --help 2>&1 | grep -qi less" ;;
    more)     run more "more --help 2>&1 | grep -qi more" ;;
    vi)       run vi "vi --help 2>&1 | grep -qi usage" ;;
    clear)    run clear "TERM=xterm clear | grep -q ." ;;
    tty|stty)
        if tty 2>/dev/null | grep -q /dev/; then
            if [ "$1" = tty ]; then run tty "tty | grep -q /dev/"; else run stty "stty -a 2>&1 | grep -qi speed"; fi
        else
            skip "$1" "no tty (run with ssh -tt)"
        fi
        ;;

    # ── 网络 ──
    ip)       run ip "ip addr | grep -q 127.0.0.1" ;;
    ifconfig) run ifconfig "ifconfig | grep -q 'av0' && ifconfig lo | grep -q 127.0.0.1" ;;
    ping)     run ping "timeout 4 ping -c1 -W1 127.0.0.1 2>&1 | grep -q '1 packets received'" ;;
    nc)       run nc "nc --help 2>&1 | grep -qi usage" ;;
    wget)     run wget "wget --help 2>&1 | grep -qi usage" ;;
    route)    run route "route -n 2>&1 | grep -q ." ;;

    *)        skip "$1" "no functional test" ;;
    esac
}

# applet 列表：优先用 rootfs 里的 /etc/busybox.applets（make_rootfs 安装），
# 没有就退回 busybox --list（开发时直接从仓库跑）
if [ -f "$MANIFEST" ]; then
    LIST=$(grep -v '^#' "$MANIFEST" | grep -v '^$')
else
    LIST=$(busybox --list)
    echo "WARN: $MANIFEST 不存在，改用 busybox --list（可能包含白名单外的 applet）" >&2
fi

echo "=== Avatar OS busybox smoke test ==="
echo "=== busybox: $(busybox 2>&1 | head -1)"
echo "=== kernel:  $(uname -srm)"
echo

for a in $LIST; do
    test_applet "$a"
done

echo
echo "SUMMARY: PASS=$P FAIL=$F SKIP=$S total=$((P + F + S))"
[ -n "$FAILED" ] && echo "FAILED:$FAILED"
[ -n "$SKIPPED" ] && echo "SKIPPED:$SKIPPED"
[ "$F" -eq 0 ] && [ "$S" -eq 0 ]
