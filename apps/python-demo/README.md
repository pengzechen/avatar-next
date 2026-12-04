# Python demo: Flask + nginx static

`flask_app.py` 是一个不依赖数据库的小 Flask 应用，默认监听
`0.0.0.0:8000`（QEMU `run-net` 的 hostfwd `18000 -> guest:8000`）。

接口：

- `/`：HTML 页面
- `/api/info`：版本 / 主机名 / 进程信息
- `/api/time`：unix + monotonic 时间
- `/api/echo`：POST JSON/文本回显
- `/healthz`：健康检查

启动（开发服务器）：

```sh
python3 /root/daemonize.py /tmp/flask.log /usr/bin/python3 /root/flask_app.py
```

也可以用 **gunicorn**（已实测）：

```sh
pip install --no-cache-dir gunicorn
cd /root
python3 /root/daemonize.py /tmp/gunicorn.log /usr/bin/gunicorn \
    --chdir /root --workers 2 --bind 0.0.0.0:8000 --access-logfile - \
    flask_app:app
```

gunicorn 监听 `0.0.0.0:8000`，宿主机 `18000 -> 8000`，响应头会变成
`Server: gunicorn`。

2026-12 起 `pip install uwsgi` **可以跑通**（2.0.31 源码构建）。
之前失败的原因不在 uWSGI，而在内核和 rootfs：

- `execve` 把单条 argv 静默截断到 255 字节，`/bin/sh -c "gcc ..."`
  传给 gcc 的命令行不完整，报 `gcc: fatal error: no input files`；
- 全局 fd 池只有 128，`ld` 链接约 150 个 `.o` 时报
  `No file descriptors available`；
- GCC overlay 缺 `linux-headers`，Python overlay 缺 `python3-dev`；
- uWSGI 的 robust mutex 探测遇到 `FUTEX_LOCK_PI`/`get_robust_list`
  返回 ENOSYS 后直接 `exit(1)`。

修复后：

```sh
pip install uwsgi
cat >/tmp/wsgi.py <<'PY'
def application(environ, start_response):
    start_response("200 OK", [("Content-Type", "text/plain")])
    return [b"hello-uwsgi\n"]
PY
uwsgi --http-socket 127.0.0.1:18091 --wsgi-file /tmp/wsgi.py \
      --master --processes 1
# 访问 127.0.0.1:18091 返回 hello-uwsgi
```

`--http`（uWSGI 自带的独立 http 路由进程）仍会超时，当前请用
`--http-socket`；nginx 若要 `uwsgi_pass` 还需要重新构建带
`http_uwsgi_module` 的 nginx。gunicorn 仍是可用的备选方案。

宿主机访问：

```sh
curl http://127.0.0.1:18000/
curl http://127.0.0.1:18000/api/info
curl -X POST -H 'Content-Type: application/json' -d '{"hello":"avatar"}' \
     http://127.0.0.1:18000/api/echo
```

`nginx-static.conf` 是静态 nginx 的配置（监听 8080，避免和内核/旧 nginx
的 80 端口冲突）。当前 nginx 构建**没有** `http_proxy`/`fastcgi` 模块，
不能把 `/` 反代到 Flask；只能作为静态文件服务器。要反代需要：

1. 重新编译带 `http_proxy` 的 nginx；
2. 给 guest 补 loopback（Flask 监听 127.0.0.1 时 nginx 才能连上）。

当前镜像里 `flask_app.py` 已部署在 `/root/`，日志 `/tmp/flask.log`。
