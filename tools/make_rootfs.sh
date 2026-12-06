#!/bin/sh
# SPDX-License-Identifier: MIT
#
# tools/make_rootfs.sh — 从 staging 目录生成 rootfs 镜像
#
# 由顶层 Makefile 的 $(ROOTFS_IMG) 规则调用。所有配置都通过环境变量传入
# （变量名与 Makefile 保持一致），镜像路径作为第一个参数。把这段逻辑放在
# 脚本里而不是 Makefile recipe 里，是为了让顶层 Makefile 只保留依赖关系。
#
# 依赖：mkfs.ext4（e2fsprogs >= 1.43，支持 -d）；ROOTFS_MBR=1 时还要
#       tools/make_mbr_image.sh。

set -eu

ROOTFS_IMG=${1:?usage: make_rootfs.sh <rootfs-img>}
: "${ARCH:?}" "${ROOTFS_STAGE:?}" "${ROOTFS_SIZE_MB:?}" "${ROOTFS_MBR:?}"
: "${FAT_PART_MB:?}" "${FAT_MOUNT_POINT:?}" "${BUILD_DIR:?}" "${LTP_BIN_DIR:?}"

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)

# install_bin <源文件> <目标名>：空变量/文件不存在时跳过。
install_bin()
{
    src=$1
    name=$2

    [ -n "$src" ] || return 0
    [ -f "$src" ] || return 0
    cp "$src" "$ROOTFS_STAGE/bin/$name"
    chmod +x "$ROOTFS_STAGE/bin/$name"
    echo "  [$name installed → /bin/$name]"
}

echo "=== Building rootfs for $ARCH: $ROOTFS_IMG ==="
rm -rf "$ROOTFS_STAGE"
mkdir -p "$ROOTFS_STAGE/bin"
# 虚拟文件系统挂载点（pseudofs 在内核侧拦截，ext4 只需目录项存在）
mkdir -p "$ROOTFS_STAGE/dev" "$ROOTFS_STAGE/proc" "$ROOTFS_STAGE/sys"
# FAT 挂载点（默认 /boot）在 ext4 里也要有目录项，这样 `ls /` 看得到
mkdir -p "$ROOTFS_STAGE$FAT_MOUNT_POINT"
mkdir -p "$ROOTFS_STAGE/root" "$ROOTFS_STAGE/tmp" "$ROOTFS_STAGE/etc" \
         "$ROOTFS_STAGE/var/log"

# 本地回环/主机名。musl 的 socket.getfqdn()/gethostbyaddr() 会查这里；
# 没有条目时单标签主机名会走 DNS（SERVFAIL），python -m http.server 在
# HTTPServer.server_bind() 里就会卡住 5 秒以上。
cat > "$ROOTFS_STAGE/etc/hosts" <<'HOSTS'
127.0.0.1 localhost avatar
HOSTS

# 安装 busybox
if [ -f "apps/busybox-$ARCH" ]; then
    cp "apps/busybox-$ARCH" "$ROOTFS_STAGE/busybox"
    chmod +x "$ROOTFS_STAGE/busybox"

    # 运行期不需要调试符号：带 debug 的 static-PIE busybox 约 6 MiB，
    # strip 后约 1.2 MiB。内核 ELF loader 目前会把整个文件读进内存
    # （见 kernel/linux/exec/elf_loader.c），每次 exec 都要从 SD 读这个
    # 大小；RK3588 实测 /bin/busybox true 从 0.64s 降到 0.12s。
    # 原件 apps/busybox-$ARCH 保持带符号，只 strip 装进镜像的副本。
    if command -v "${ARCH}-linux-musl-strip" >/dev/null 2>&1; then
        "${ARCH}-linux-musl-strip" --strip-unneeded "$ROOTFS_STAGE/busybox" 2>/dev/null || true
    fi

    # 硬链接而不是 cp：busybox 每个架构 5-6 MiB，15 份副本要白吃 ~75-86 MiB
    # 镜像空间（实测 aarch64 的 /bin 里光这一项就 86 MiB）。硬链接共享同一个
    # inode，mkfs.ext4 -d 会原样保留（已验证），busybox 靠 argv[0] 认 applet，
    # 所以 /bin/ls 和 /busybox 同 inode 与原行为完全等价。
    # 不用符号链接：exec 路径不必依赖 readlink，和原来的独立文件最接近。
    for applet in sh ls cat echo printf pwd mkdir rmdir rm cp mv ln grep find ps kill dd time \
                  mkfifo mknod \
                  uname id hostname whoami ifconfig route netstat ip ping nc wget \
                  vi sed awk head tail sort uniq tr cut date sleep touch \
                  chmod chown mount umount df du free uptime dmesg less more \
                  env printenv mktemp tar gzip gunzip md5sum sha256sum base64 \
                  test [ expr seq xargs wc od tee comm diff cmp paste stat \
                  nproc install timeout \
                  dirname basename readlink realpath which \
                  tty stty clear busybox; do
        ln "$ROOTFS_STAGE/busybox" "$ROOTFS_STAGE/bin/$applet"
    done
    echo "  [busybox + applets installed (hardlinked)]"
else
    echo "ERROR: apps/busybox-$ARCH 不存在（rootfs 会没有 shell）"
    echo "       → 先运行 tools/fetch_bins.sh"
    exit 1
fi

# 安装所有 .bin.elf 优先于裸 .bin
installed=0
for elf in "$BUILD_DIR"/*.bin.elf; do
    [ -f "$elf" ] || continue
    name=$(basename "$elf" .bin.elf)
    cp "$elf" "$ROOTFS_STAGE/$name"
    chmod +x "$ROOTFS_STAGE/$name"
    echo "  [$name installed (bin.elf)]"
    installed=$((installed + 1))
done
for elf in "$BUILD_DIR"/*.elf; do
    [ -f "$elf" ] || continue
    case "$elf" in
    *.bin.elf | */kernel_*.elf) continue ;;
    esac
    name=$(basename "$elf" .elf)
    cp "$elf" "$ROOTFS_STAGE/$name"
    chmod +x "$ROOTFS_STAGE/$name"
    echo "  [$name installed (elf)]"
    installed=$((installed + 1))
done
if [ "$installed" -eq 0 ]; then
    for bin in "$BUILD_DIR"/*.bin; do
        [ -f "$bin" ] || continue
        name=$(basename "$bin" .bin)
        cp "$bin" "$ROOTFS_STAGE/$name"
        chmod +x "$ROOTFS_STAGE/$name"
        echo "  [$name installed (bin)]"
    done
fi

# 安装用户态程序（变量为空或文件不存在时自动跳过）
install_bin "${VMM_RUN_BIN:-}" vmm-run
install_bin "${EPOLL_PERF_BIN:-}" epoll_perf
install_bin "${RACETEST_BIN:-}" racetest
install_bin "${REBOOT_BIN:-}" reboot
install_bin "${AI_TEST_BIN:-}" ai-test
install_bin "${TCM_PROBE_BIN:-}" tcm-probe
install_bin "${IME_PROBE_BIN:-}" ime-probe
install_bin "${RTPS_BIN:-}" rtps
install_bin "${RTCTL_BIN:-}" rtctl
install_bin "${RTEVENT_BIN:-}" rt-event-test
install_bin "${RTDEMO_USER_BIN:-}" rt-demo
install_bin "${TASKIPC_BIN:-}" task-ipc
install_bin "${TASKCOMP_BIN:-}" task-completion
install_bin "${DMATEST_BIN:-}" dmatest
install_bin "${DRMTEST_BIN:-}" drmtest

# poweroff 复用同一个二进制，按 argv[0] 区分
if [ -f "$ROOTFS_STAGE/bin/reboot" ]; then
    ln -sf reboot "$ROOTFS_STAGE/bin/poweroff"
fi

# 安装 nginx（如果存在对应架构的静态 musl 构建）
if [ -n "${NGINX_BIN:-}" ] && [ -f "$NGINX_BIN" ]; then
    mkdir -p "$ROOTFS_STAGE/bin" "$ROOTFS_STAGE/etc/nginx" "$ROOTFS_STAGE/www"
    cp "$NGINX_BIN" "$ROOTFS_STAGE/bin/nginx"
    chmod +x "$ROOTFS_STAGE/bin/nginx"
    printf '%s\n' \
        'worker_processes  1;' \
        'master_process off;' \
        'error_log /tmp/nginx-error.log info;' \
        'pid /tmp/nginx.pid;' \
        'events { worker_connections 64; }' \
        'http {' \
        '    access_log off;' \
        '    server {' \
        '        listen 80;' \
        '        root /www;' \
        '        location / { index index.html; }' \
        '    }' \
        '}' >"$ROOTFS_STAGE/etc/nginx/nginx.conf"
    printf '%s\n' '<html><body><h1>Avatar nginx</h1></body></html>' >"$ROOTFS_STAGE/www/index.html"
    # master_process off：AF_UNIX socketpair 已经有了，但 ngx_channel 还需要
    # sendmsg/recvmsg 的 SCM_RIGHTS 传监听 fd，master 空闲循环还需要
    # rt_sigsuspend —— 这两样仍缺。单进程模式不需要它们，能正常 serve。
    echo "  [nginx installed → /bin/nginx (master_process off)]"
fi

# 安装 Redis（静态 musl server/cli；tools/build_redis.sh 生成）
if [ -n "${REDIS_SERVER_BIN:-}" ] && [ -f "$REDIS_SERVER_BIN" ]; then
    mkdir -p "$ROOTFS_STAGE/bin" "$ROOTFS_STAGE/etc" "$ROOTFS_STAGE/var/lib/redis" "$ROOTFS_STAGE/var/log"
    cp "$REDIS_SERVER_BIN" "$ROOTFS_STAGE/bin/redis-server"
    chmod +x "$ROOTFS_STAGE/bin/redis-server"
    if [ -n "${REDIS_CLI_BIN:-}" ] && [ -f "$REDIS_CLI_BIN" ]; then
        cp "$REDIS_CLI_BIN" "$ROOTFS_STAGE/bin/redis-cli"
        chmod +x "$ROOTFS_STAGE/bin/redis-cli"
    fi

    # 默认按“本机缓存/开发服务”配置：
    #   - 监听 0.0.0.0:6379，方便 QEMU hostfwd 到宿主；无密码 + protected-mode no
    #     只适合 hostfwd 绑 127.0.0.1 的本地开发场景。
    #   - tcp-backlog 32：lwIP 的 TCP_LISTEN_BACKLOG 上限很低，Redis 默认 511
    #     会让 ksock_listen() 收到 ERR_ARG（日志里 "listen: Address in use"）。
    #   - save "" / appendonly no：暂时关掉持久化。BGSAVE/daemonize 都会 fork，
    #     而当前 fork 的 COW 复制对 Redis 这类多线程 + mmap 堆的进程还不稳定
    #     （bio 线程会 SIGSEGV）。纯内存缓存不受影响。
    cat >"$ROOTFS_STAGE/etc/redis.conf" <<'REDISCONF'
bind 0.0.0.0
protected-mode no
port 6379
tcp-backlog 32
daemonize no
supervised no
pidfile /tmp/redis.pid
logfile ""
dir /var/lib/redis
save ""
appendonly no
databases 16
maxmemory 64mb
maxmemory-policy allkeys-lru
# BGSAVE/daemonize 会 fork，当前 fork 的 COW 对 Redis bio 线程还不稳定；
# 默认禁用 BGSAVE，避免误触发。SAVE（同步）仍可用。
rename-command BGSAVE ""
REDISCONF
    echo "  [redis installed → /bin/redis-server /bin/redis-cli, config /etc/redis.conf]"
fi

# 安装 guest Linux 镜像（AI rootfs 跳过：K3 的 AI 镜像不需要 guest，省 ~21 MiB；
# VMM=0 也跳过：内核里没有 guest loader / /dev/vmm，装进去纯属死重量）
if [ "${AI_ROOTFS:-0}" != "1" ] && [ "${VMM:-1}" = "1" ]; then
# 安装 guest Linux 镜像（供 GUEST_LINUX 直启 / vmm-run 从 rootfs 加载）
# 目录名与 include/vmm/guest_loader.h 的 GUEST_LINUX_*_PATH 必须一致。
if [ "$ARCH" = "riscv64" ]; then
    missing=0
    for f in imgs/guests/rv64/linux.bin imgs/guests/rv64/linux.dtb \
        ${RISCV_GUEST_SMP_DTBS:-} imgs/guests/rv64/initrd.gz; do
        if [ ! -f "$f" ]; then
            echo "ERROR: missing guest image $f"
            echo "       → 先运行 tools/fetch_bins.sh（二进制资产已移出代码仓库）"
            missing=1
        fi
    done
    if [ "$missing" -ne 0 ]; then exit 1; fi
    mkdir -p "$ROOTFS_STAGE/guests/rv64"
    cp imgs/guests/rv64/linux.bin "$ROOTFS_STAGE/guests/rv64/linux.bin"
    cp imgs/guests/rv64/linux.dtb "$ROOTFS_STAGE/guests/rv64/linux.dtb"
    if [ -n "${RISCV_GUEST_SMP_DTBS:-}" ]; then
        cp ${RISCV_GUEST_SMP_DTBS} "$ROOTFS_STAGE/guests/rv64/"
    fi
    cp imgs/guests/rv64/initrd.gz "$ROOTFS_STAGE/guests/rv64/initrd.gz"
    echo "  [RISC-V Linux guest installed → /guests/rv64 (1cpu + smp DTBs)]"
fi

if [ "$ARCH" = "x86_64" ]; then
    missing=0
    for f in imgs/guests/x86_64/bzImage imgs/guests/x86_64/initrd.gz; do
        if [ ! -f "$f" ]; then
            echo "ERROR: missing guest image $f"
            echo "       → 先运行 tools/fetch_bins.sh（二进制资产已移出代码仓库）"
            missing=1
        fi
    done
    if [ "$missing" -ne 0 ]; then exit 1; fi
    mkdir -p "$ROOTFS_STAGE/guests/x86_64"
    cp imgs/guests/x86_64/bzImage "$ROOTFS_STAGE/guests/x86_64/bzImage"
    cp imgs/guests/x86_64/initrd.gz "$ROOTFS_STAGE/guests/x86_64/initrd"
    echo "  [x86_64 Linux guest installed → /guests/x86_64]"
fi

if [ "$ARCH" = "aarch64" ]; then
    missing=0
    for f in imgs/guests/aarch64/linux.bin ${GUEST_LINUX_DTB_SRC:-} \
        ${GUEST_LINUX_BASE_DTB_SRC:-} ${GUEST_LINUX_MULTI_DTBS:-} \
        imgs/guests/aarch64/initrd.gz; do
        if [ ! -f "$f" ]; then
            echo "ERROR: missing guest image $f"
            echo "       → 先运行 tools/fetch_bins.sh（二进制资产已移出代码仓库）"
            missing=1
        fi
    done
    if [ "$missing" -ne 0 ]; then exit 1; fi
    mkdir -p "$ROOTFS_STAGE/guests/linux"
    cp imgs/guests/aarch64/linux.bin "$ROOTFS_STAGE/guests/linux/linux.bin"
    cp ${GUEST_LINUX_DTB_SRC} "$ROOTFS_STAGE/guests/linux/linux.dtb"
    cp ${GUEST_LINUX_BASE_DTB_SRC} "$ROOTFS_STAGE/guests/linux/linux-1cpu.dtb"
    if [ -n "${GUEST_LINUX_MULTI_DTBS:-}" ]; then
        cp ${GUEST_LINUX_MULTI_DTBS} "$ROOTFS_STAGE/guests/linux/"
    fi
    cp imgs/guests/aarch64/initrd.gz "$ROOTFS_STAGE/guests/linux/initrd.gz"
    echo "  [AArch64 Linux guest installed → /guests/linux (${GUEST_LINUX_DTB_SRC}; runtime: 1cpu + smp DTBs)]"
fi

fi

# 安装 Dropbear SSH 服务器（三架构命名统一为 dropbearmulti-<arch>）
DROPBEAR_MULTI="apps/dropbear-2024.86/dropbearmulti-$ARCH"
DROPBEAR_STRIP="$ARCH-linux-musl-strip"
if [ -f "$DROPBEAR_MULTI" ]; then
    mkdir -p "$ROOTFS_STAGE/usr/sbin" "$ROOTFS_STAGE/usr/bin" "$ROOTFS_STAGE/etc/dropbear"
    "$DROPBEAR_STRIP" -o "$ROOTFS_STAGE/usr/sbin/dropbearmulti" "$DROPBEAR_MULTI"
    chmod +x "$ROOTFS_STAGE/usr/sbin/dropbearmulti"
    ln -sf dropbearmulti "$ROOTFS_STAGE/usr/sbin/dropbear"
    ln -sf ../sbin/dropbearmulti "$ROOTFS_STAGE/usr/bin/dropbearkey"
    echo "  [dropbear SSH installed]"

    # 预置 host key：SSH_HOSTKEY=<path> 显式指定；否则在 x86_64 开发机上用
    # 仓库里的 dropbearmulti-x86_64 生成一次并缓存在 .ssh_hostkey_ed25519
    # （gitignore），这样反复 make rootfs 指纹也不变。
    SSH_HOSTKEY="${SSH_HOSTKEY:-}"
    if [ -z "$SSH_HOSTKEY" ] && [ "$(uname -m)" = "x86_64" ] && \
       [ -x "apps/dropbear-2024.86/dropbearmulti-x86_64" ]; then
        SSH_HOSTKEY="apps/dropbear-2024.86/.ssh_hostkey_ed25519"
        if [ ! -f "$SSH_HOSTKEY" ]; then
            apps/dropbear-2024.86/dropbearmulti-x86_64 dropbearkey \
                -t ed25519 -f "$SSH_HOSTKEY" >/dev/null 2>&1
        fi
    fi
    if [ -n "$SSH_HOSTKEY" ] && [ -f "$SSH_HOSTKEY" ]; then
        cp "$SSH_HOSTKEY" "$ROOTFS_STAGE/etc/dropbear/dropbear_ed25519_host_key"
        chmod 600 "$ROOTFS_STAGE/etc/dropbear/dropbear_ed25519_host_key"
        echo "  [dropbear host key installed]"
    fi
fi

# /etc/rcS：kernel/main.c 在进入交互 shell 前执行它（见那里的 bb_argv）。
# 负责启动 sshd/redis，并后台预热 python/g++ 的块缓存（不阻塞 shell）；
# -R 首次启动生成 host key，-B 允许空密码
# （QEMU 只把 22 端口 hostfwd 到 127.0.0.1，适合本地开发）。
#
# dropbear 的日志走 stderr（见 dbutil.c 的 generic_dropbear_log），而 rcS
# 是从交互 shell 里 source 的 —— 不重定向的话每条 Child connection /
# Auth succeeded 都会打到串口，把 shell 提示符冲得没法用。这里统一追加到
# /var/log/dropbear.log，需要时 `tail -f /var/log/dropbear.log` 看。
cat > "$ROOTFS_STAGE/etc/rcS" <<'EOS'
#!/bin/sh
if [ -x /usr/sbin/dropbear ]; then
    /usr/sbin/dropbear -R -B -p 22 >>/var/log/dropbear.log 2>&1
fi
if [ -x /bin/redis-server ] && [ -f /etc/redis.conf ]; then
    /bin/redis-server /etc/redis.conf >>/var/log/redis.log 2>&1 &
fi

# 后台预热块缓存：python/g++ 第一次启动要读十几 MB 的 libpython/
# stdlib/libstdc++/cc1plus，不预热的话登录后第一条命令还要等 1~2 s。
# 放后台，不阻塞 shell 启动。
(
    if command -v python3 >/dev/null 2>&1; then
        python3 --version >/dev/null 2>&1
        python3 -c 'import os,sys,re,json,math,subprocess,pathlib,time' >/dev/null 2>&1
    fi
    if command -v g++ >/dev/null 2>&1; then
        g++ --version >/dev/null 2>&1
        printf 'int main(){return 0;}\n' > /tmp/.cache-warm.cpp
        g++ -O0 -c /tmp/.cache-warm.cpp -o /tmp/.cache-warm.o >/dev/null 2>&1
        rm -f /tmp/.cache-warm.cpp /tmp/.cache-warm.o
    fi
) &
EOS
chmod +x "$ROOTFS_STAGE/etc/rcS"

# 可选：把开发机公钥装进镜像，用于 dropbear 公钥登录（默认空密码即可）。
if [ -n "${SSH_AUTHORIZED_KEYS:-}" ] && [ -f "${SSH_AUTHORIZED_KEYS}" ]; then
    mkdir -p "$ROOTFS_STAGE/root/.ssh"
    cp "$SSH_AUTHORIZED_KEYS" "$ROOTFS_STAGE/root/.ssh/authorized_keys"
    chmod 700 "$ROOTFS_STAGE/root/.ssh"
    chmod 600 "$ROOTFS_STAGE/root/.ssh/authorized_keys"
    echo "  [ssh authorized_keys installed]"
fi

# AI rootfs：yolo-detect + ncnn 模型 + 测试图
if [ "${AI_ROOTFS:-0}" = "1" ]; then
    install_bin "${YOLO_DETECT_BIN:-}" yolo-detect
    mkdir -p "$ROOTFS_STAGE/models"
    for f in "${YOLO_MODEL_PARAM:-}" "${YOLO_MODEL_BIN:-}" "${YOLO_TEST_IMAGE:-}"; do
        if [ -n "$f" ] && [ -f "$f" ]; then
            cp "$f" "$ROOTFS_STAGE/models/"
            echo "  [ai model $(basename "$f") → /models/]"
        fi
    done
fi

# 安装 LTP 测例（如果已编译）—— AI rootfs 不装（省 ~109 MiB）
if [ "${AI_ROOTFS:-0}" != "1" ] && [ -d "$LTP_BIN_DIR" ] &&
    [ "$(ls -1 "$LTP_BIN_DIR"/*.sh "$LTP_BIN_DIR"/[a-z]* 2>/dev/null | wc -l)" -gt 1 ]; then
    mkdir -p "$ROOTFS_STAGE/ltp"
    cp "$LTP_BIN_DIR"/* "$ROOTFS_STAGE/ltp/"
    # 测例是 musl **static-pie** 且带完整调试信息（每个 ~1 MiB，105 个合计
    # 87-113 MiB），运行期根本用不到符号表。安装时 strip 掉：实测
    # aarch64 104->33、riscv64 113->25、x86_64 87->30 MiB。
    # 只 strip 装进镜像的副本 —— tests/ltp/bin/ 下的原件保持带符号，
    # 宿主侧 gdb 排查失败测例时还能用。
    if command -v "$ARCH-linux-musl-strip" >/dev/null 2>&1; then
        find "$ROOTFS_STAGE/ltp" -maxdepth 1 -type f ! -name '*.sh' \
            -exec "$ARCH-linux-musl-strip" {} + 2>/dev/null || true
    fi
    chmod +x "$ROOTFS_STAGE/ltp/"*
    echo "  [LTP testcases installed → /ltp/ (stripped)]"
fi

# 可选：安装 musl GCC 开发环境 overlay（tools/make_gcc_dev_overlay.sh 生成）。
# 只合并 /usr 和 /lib，避免 Alpine 的 /etc/passwd、/etc/apk 覆盖 Avatar 自己的。
if [ -n "${GCC_DEV_ROOTFS:-}" ]; then
    [ -d "$GCC_DEV_ROOTFS/usr" ] || { echo "ERROR: bad GCC_DEV_ROOTFS=$GCC_DEV_ROOTFS" >&2; exit 1; }
    mkdir -p "$ROOTFS_STAGE/lib"
    cp -a "$GCC_DEV_ROOTFS/usr/." "$ROOTFS_STAGE/usr/"
    cp -a "$GCC_DEV_ROOTFS/lib/." "$ROOTFS_STAGE/lib/"
    echo "  [musl GCC dev overlay installed → /usr/bin/gcc]"

    # 给用户一个开箱即用的小项目：/root/demo 里 `make` 就能出 C/C++ 两个程序。
    if [ -d "apps/gcc-demo" ]; then
        mkdir -p "$ROOTFS_STAGE/root/demo"
        cp -a apps/gcc-demo/. "$ROOTFS_STAGE/root/demo/"
        chmod +x "$ROOTFS_STAGE/root/demo/Makefile"
        echo "  [demo project installed → /root/demo (make)]"
    fi
fi

# 可选：安装 musl Python overlay（tools/make_python_dev_overlay.sh 生成）。
if [ -n "${PYTHON_DEV_ROOTFS:-}" ]; then
    [ -d "$PYTHON_DEV_ROOTFS/usr" ] || { echo "ERROR: bad PYTHON_DEV_ROOTFS=$PYTHON_DEV_ROOTFS" >&2; exit 1; }
    mkdir -p "$ROOTFS_STAGE/lib"
    cp -a "$PYTHON_DEV_ROOTFS/usr/." "$ROOTFS_STAGE/usr/"
    cp -a "$PYTHON_DEV_ROOTFS/lib/." "$ROOTFS_STAGE/lib/"
    if [ -d "$PYTHON_DEV_ROOTFS/etc/ssl" ]; then
        mkdir -p "$ROOTFS_STAGE/etc"
        cp -a "$PYTHON_DEV_ROOTFS/etc/ssl" "$ROOTFS_STAGE/etc/"
    fi
    cp apps/python-demo/hello.py "$ROOTFS_STAGE/root/hello.py"
    if [ -f apps/python-demo/flask_app.py ]; then
        cp apps/python-demo/flask_app.py "$ROOTFS_STAGE/root/flask_app.py"
        cp apps/python-demo/daemonize.py "$ROOTFS_STAGE/root/daemonize.py"
        chmod +x "$ROOTFS_STAGE/root/daemonize.py"
        echo "  [Flask demo installed → /root/flask_app.py]"
    fi

    # pip 访问 PyPI：/etc/hosts 固定 Fastly 的 anycast IP。历史上 musl 的
    # getaddrinfo 因内核 sendmsg/recvmsg 未实现而走不通；现在内核已补上，
    # 但这里保留固定入口作为兜底（不依赖外部 DNS 的可用性）。时间由内核从
    # ext4 superblock 的 write_time 设置，TLS 证书校验正常，不需要
    # trusted-host / 关闭校验。
    mkdir -p "$ROOTFS_STAGE/etc"
    touch "$ROOTFS_STAGE/etc/hosts"
    # 只固定 TUNA。不要把 pypi.org / files.pythonhosted.org 钉到 Fastly 的
    # anycast IP：该地址在部分网络下不可达或证书不匹配，pip 会报
    # "[SSL] record layer failure"；pypi.org 需要时让它走正常 DNS。
    if ! grep -q 'pypi.tuna.tsinghua.edu.cn' "$ROOTFS_STAGE/etc/hosts" 2>/dev/null; then
        echo '101.6.15.130 pypi.tuna.tsinghua.edu.cn' >> "$ROOTFS_STAGE/etc/hosts"
    fi

    # 默认走清华 TUNA 镜像；HTTPS 证书由内核的墙上时钟保证可校验。
    cat > "$ROOTFS_STAGE/etc/pip.conf" <<'PIPCONF'
[global]
index-url = https://pypi.tuna.tsinghua.edu.cn/simple
# 不走 pypi.org 的版本自检：pypi.org 可能不可达，pip 启动会先等 TCP 超时。
disable-pip-version-check = true
timeout = 60
# rich 的进度条依赖后台刷新线程/终端重绘；Avatar 的串口/PTY 下经常只在
# 结束时刷一次。用 raw 模式输出 "Progress N of M" 行，随下载递增。
progress-bar = raw
PIPCONF

    echo "  [musl Python installed → /usr/bin/python3, /root/hello.py]"
    echo "  [pip index → 清华 TUNA]"
fi

# 可选：把一棵源码树放进 /root/avatar（自举实验用）。调用方负责先裁剪
# （不要带 .git/build/tests/ltp/src 这些；2G 镜像也装不下整棵 4.5G 树）。
if [ -n "${ROOTFS_SRC_DIR:-}" ]; then
    [ -d "$ROOTFS_SRC_DIR" ] || { echo "ERROR: bad ROOTFS_SRC_DIR=$ROOTFS_SRC_DIR" >&2; exit 1; }
    echo "  [source tree → /root/avatar]"
    mkdir -p "$ROOTFS_STAGE/root/avatar"
    cp -a "$ROOTFS_SRC_DIR/." "$ROOTFS_STAGE/root/avatar/"
fi

# /etc/passwd: root 无密码；nobody 供 LTP getpwnam("nobody") 使用
printf 'root::0:0:root:/root:/bin/sh\nnobody:x:65534:65534:nobody:/tmp:/bin/sh\n' >"$ROOTFS_STAGE/etc/passwd"

# /etc/resolv.conf：静态 IP 模型下 QEMU user-net 的 DNS 是网段第 3 个地址
# （192.168.7.3），不是网关 .2。musl 的 getaddrinfo 会读这里。
printf 'nameserver %s\n' "${DNS_SERVER:-192.168.7.3}" >"$ROOTFS_STAGE/etc/resolv.conf"
echo "  [/etc/resolv.conf → DNS ${DNS_SERVER:-192.168.7.3}]"
printf 'root:x:0:\nnogroup:x:65534:\n' >"$ROOTFS_STAGE/etc/group"
echo "  [/etc/passwd + group created]"

# /etc/wifi.conf：rtw89 station 的回退配置；优先读 FAT p1 的
# /boot/wifi.conf（插到 Windows 上可直接编辑）。
# 构建时可传 WIFI_SSID/WIFI_PSK，留空则只生成模板，到板子上编辑。
{
    echo '# Avatar OS WiFi station config (read at boot by driver/wifi/station)'
    echo '# Prefer /boot/wifi.conf (FAT p1, editable from Windows).'
    echo '# ssid: 1..32 bytes; psk: 8..63 byte WPA2 passphrase.'
    printf 'ssid=%s\n' "${WIFI_SSID:-}"
    printf 'psk=%s\n' "${WIFI_PSK:-}"
} >"$ROOTFS_STAGE/etc/wifi.conf"
chmod 600 "$ROOTFS_STAGE/etc/wifi.conf"
if [ -n "${WIFI_SSID:-}" ] && [ -n "${WIFI_PSK:-}" ]; then
    echo "  [/etc/wifi.conf ← WIFI_SSID=${WIFI_SSID}]"
else
    echo "  [/etc/wifi.conf ← empty template; set WIFI_SSID/WIFI_PSK or edit on board]"
fi

# 用 staging 目录直接构建 ext4 镜像，无需挂载
if [ "$ROOTFS_MBR" = "1" ]; then
    ROOTFS_BLOCK_SIZE="${ROOTFS_BLOCK_SIZE:-1024}" "$SCRIPT_DIR/make_mbr_image.sh" "$ROOTFS_STAGE" "$ROOTFS_IMG" "$ROOTFS_SIZE_MB" "$FAT_PART_MB"
else
    dd if=/dev/zero of="$ROOTFS_IMG" bs=1M count="$ROOTFS_SIZE_MB" status=none
    mkfs.ext4 -q -b "${ROOTFS_BLOCK_SIZE:-1024}" -L "avatarfs" -d "$ROOTFS_STAGE" "$ROOTFS_IMG"
fi
rm -rf "$ROOTFS_STAGE"
echo "Rootfs ready: $ROOTFS_IMG"
