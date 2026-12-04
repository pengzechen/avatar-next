# nginx on Avatar OS

当前支持三个架构：**aarch64 / riscv64 / x86_64**。

- 版本：nginx `1.26.3`
- 构建：静态 musl + static-PIE，epoll 事件模型
- 运行模式：**单进程**（`master_process off`）
- 已验证：`/bin/nginx` 启动后宿主机 `curl` 返回
  `<html><body><h1>Avatar nginx</h1></body></html>`

> **为什么默认单进程**：AF_UNIX `socketpair()` 和 `eventfd2` 已在
> 2026-12 补齐，但 nginx master/worker 模式还需要 `sendmsg()/recvmsg()`
> 的 **SCM_RIGHTS** fd 传递（`ngx_channel` 用它把监听 socket 交给
> worker）和 `rt_sigsuspend()`（master 空闲循环）。这两样仍然没有，
> 所以 `master_process off` 先保留；单进程模式不需要它们，HTTP 服务
> 功能完整。

---

## 一、构建

```bash
tools/build_nginx.sh aarch64
tools/build_nginx.sh riscv64
tools/build_nginx.sh x86_64
```

产物：`apps/nginx-<arch>`（`/apps/nginx-*` 在 `.gitignore` 里，属于本地
构建产物，不入库）。

源码树默认放在 **`apps/nginx-1.26.3/`**，和 `apps/dropbear-2024.86/` 一样
是 vendored 本地目录（`.gitignore` 忽略，不入库）。源码树不存在时脚本会
下载 `https://nginx.org/download/nginx-1.26.3.tar.gz`；离线环境也可以
指定已有源码树：

```bash
NGINX_SRC=/path/to/nginx-1.26.3 tools/build_nginx.sh riscv64
```

脚本里处理了交叉编译 nginx 的三个坑：

1. `auto/cc/name` 的 `ngx_feature_run=yes` 改成 `no`，configure 只编译
   探测程序，不尝试在 host 上运行目标架构二进制；
2. `auto/types/sizeof` 不执行 sizeof 测试程序，按 LP64 硬编码
   （`int=4`，其余 `8`）；
3. 删掉 `NGX_HAVE_EVENTFD`（musl 只有 `eventfd2`，nginx 的旧检测会生成
   `SYS_eventfd` 引用）。

configure 参数在脚本里，核心是 `--with-cc-opt='-static -fPIE'`、
`--with-ld-opt='-static -pie'`、关闭 PCRE/zlib/OpenSSL 及依赖模块。

---

## 二、rootfs 集成

`tools/make_rootfs.sh` 检测到 `apps/nginx-<arch>` 时会安装：

```text
apps/nginx-<arch> -> /bin/nginx
/etc/nginx/nginx.conf
/www/index.html
```

`nginx.conf` 关键内容：

```nginx
worker_processes  1;
master_process off;
error_log /tmp/nginx-error.log info;
pid /tmp/nginx.pid;
events { worker_connections 64; }
http {
    access_log off;
    server {
        listen 80;
        root /www;
        location / { index index.html; }
    }
}
```

---

## 三、运行与验证

内核默认在 `:80` 起了一个内建 HTTP server，会和 nginx 抢端口。构建内核
时必须带 `NGINX_TEST=1`，它会跳过 `http_server_init()`：

```bash
make PLATFORM=qemu-virt-aarch64 SMP=4 NGINX_TEST=1 kernel rootfs
```

启动 QEMU 时把 guest 的 80 端口 hostfwd 到宿主（`run-net` 默认只转发
22，需要自己加 8080）：

```bash
make PLATFORM=qemu-virt-aarch64 SMP=4 NGINX_TEST=1 run-net \
  QEMU_NET_FLAGS='-netdev user,id=net0,net=192.168.7.0/24,host=192.168.7.2,hostfwd=tcp:127.0.0.1:2222-192.168.7.1:22,hostfwd=tcp:127.0.0.1:8080-192.168.7.1:80 -device virtio-net-device,netdev=net0,mac=52:54:00:12:34:56'
```

guest 里：

```sh
/bin/nginx
```

宿主机：

```bash
curl http://127.0.0.1:8080/
# <html><body><h1>Avatar nginx</h1></body></html>
```

启动日志在 guest 的 `/tmp/nginx-error.log`：

```text
using the "epoll" event method
nginx/1.26.3
start worker processes
```

（单进程模式下 nginx 仍会打印 “start worker processes”，但不会再 fork
worker，也不会有 `socketpair()` 告警。）

riscv64 / x86_64 只是把 `PLATFORM`、`NET_SSH_PORT`、hostfwd 的端口换掉，
流程一样。

---

## 四、已知限制

- **master/worker 模式仍不可用**：默认配置是 `master_process off`。
  `socketpair()` 的 `ENOSYS` 已经修掉（AF_UNIX SOCK_STREAM，read/write 与
  sendmsg/recvmsg 都通），但手动改回 `master_process on` 仍会卡在：
  - `ngx_channel` 需要 `sendmsg()/recvmsg()` 的 `SCM_RIGHTS` fd 传递
    （当前 `msg_control` 被忽略，监听 fd 传不过去）；
  - master 空闲循环需要 `rt_sigsuspend()`（仍未实现）。
  所以本次只保证单进程模式。
- **eventfd**：内核现在有 `eventfd2`（含 `EFD_SEMAPHORE`/`EFD_NONBLOCK`），
  但 `tools/build_nginx.sh` 仍然删掉 `NGX_HAVE_EVENTFD`（nginx 自带的旧号
  `SYS_eventfd = 323` 在三个架构上都不对）。要启用 epoll 的 eventfd 通知，
  需要同时修 nginx 的号映射，不能只改内核。
- `--without-http_*` 的模块集合与旧文档一致：没有 rewrite/gzip/proxy/
  fastcgi 等；静态文件、index、access、headers 等基础模块可用。
- `/etc/nginx/nginx.conf` 是 rootfs 生成的固定配置；要改配置，直接改
  guest 里的 `/etc/nginx/nginx.conf` 后 `/bin/nginx -s reload`（单进程
  模式 reload 的语义也依赖信号，当前建议直接 kill 后重启）。
- **本机互通已经可用**：内核现在有 `lo`（127.0.0.1/8），nginx 的
  `listen 127.0.0.1:PORT`、`listen 0.0.0.0:PORT` 都能被同一台 Avatar 上的
  客户端（或反向代理到本机后端）连上，不再需要绕 QEMU hostfwd。
- 旧文档里的 `192.168.100.x` 是历史配置，当前是 `192.168.7.0/24`。
