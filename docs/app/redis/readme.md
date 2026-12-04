# Redis on Avatar OS

当前支持 **Redis 7.4.2**，x86_64 / aarch64 / riscv64 三个架构都编成静态 musl
可执行文件（非 PIE）。

- `redis-server`：默认随 rootfs 启动，监听 `0.0.0.0:6379`
- `redis-cli`：调试客户端
- 配置文件：`/etc/redis.conf`
- 数据目录：`/var/lib/redis`
- 日志：`/var/log/redis.log`
- 启动脚本：`/etc/rcS`（`redis-server /etc/redis.conf >>/var/log/redis.log 2>&1 &`）

## 一、构建

```bash
tools/build_redis.sh x86_64
tools/build_redis.sh aarch64
tools/build_redis.sh riscv64
```

产物：

```text
apps/redis-server-<arch>
apps/redis-cli-<arch>
```

源码树默认用 `apps/redis-7.4.2/`（vendored、gitignore）；不存在时脚本会从
`https://download.redis.io/releases/redis-7.4.2.tar.gz` 下载并解到临时目录。

构建参数的关键点：

- `MALLOC=libc`：不用 jemalloc；
- `-static -fno-pie -no-pie`：非 PIE 静态可执行。静态 PIE 在 Avatar 的 ELF
  loader 下曾出现 `.init_array` 未重定位（`call *(%rbx)` 跳到非规范地址），
  非 PIE 先绕开；
- 构建完用 `*-linux-musl-strip` 去掉符号（server 约 2.3 MiB，cli 约 0.5 MiB）。

## 二、rootfs 集成

`tools/build_redis.sh` 生成对应架构的二进制后，`make ... rootfs` 会自动：

```text
/bin/redis-server
/bin/redis-cli
/etc/redis.conf
/var/lib/redis/
```

并往 `/etc/rcS` 里加一行后台启动。默认配置（`/etc/redis.conf`）：

```text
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
```

要点：

- **`protected-mode no` + 无密码**只适合 QEMU `hostfwd` 绑 `127.0.0.1` 的本地
  开发场景，不要暴露到公网。
- **`tcp-backlog 32`**：lwIP 的 listen backlog 上限很低；Redis 默认 511 会让
  `ksock_listen()` 返回 `ERR_ARG`（日志表现为 `listen: Address in use`）。
- **`save ""` / `appendonly no`**：暂不启用持久化，见下面的限制。

## 三、运行与验证

启动后：

```sh
redis-cli ping
# PONG

redis-cli set avatar hello
# OK
redis-cli get avatar
# "hello"
redis-cli incr counter
redis-cli info server
```

手动 `SAVE` 也可以（当前配置不会自动触发）：

```sh
redis-cli save
# OK
```

从宿主机访问：`run-net`/QEMU 启动参数加一条 hostfwd，例如：

```text
hostfwd=tcp:127.0.0.1:16379-192.168.7.1:6379
```

然后：

```bash
python3 - <<'PY'
import socket
s = socket.create_connection(("127.0.0.1", 16379), 3)
s.sendall(b"*2\r\n$3\r\nGET\r\n$6\r\navatar\r\n")
print(s.recv(128))
PY
# b'$5\r\nhello\r\n'
```

## 四、已知限制

- **持久化关闭**：`BGSAVE` 和 `daemonize yes` 都会 `fork()`。当前 fork 的 COW
  复制对 Redis 这种「多线程（bio）+ mmap 堆」进程还不稳定，`bgsave` 后
  `bio_close_file` 线程会 SIGSEGV；因此默认不启用 RDB/AOF 自动持久化，
  并用 `rename-command BGSAVE ""` 禁掉手动 BGSAVE。纯内存缓存 / 会话存储
  不受影响，`SAVE` 同步保存可用。
- 没有 TLS（`BUILD_TLS=no`）和 Redis Modules；AOF 未验证。
- 没有 jemalloc，`maxmemory 64mb` + `allkeys-lru` 是按开发机内存给的保守值，
  可通过 `/etc/redis.conf` 调整。
- Redis 7.4 的 `io-threads` 默认仍是 1（单线程命令处理），未测试多 IO 线程。
- `redis-server` 以 root 运行，未做 `--uid` 降权。

## 五、相关文件

- `tools/build_redis.sh`
- `tools/make_rootfs.sh`（安装与 rcS）
- `mk/apps.mk` / `mk/rootfs.mk`（构建变量与依赖）
