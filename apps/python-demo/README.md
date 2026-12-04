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

uWSGI 目前**未跑通**，已尝试两条路：

1. `pip install uwsgi`（2.0.31 源码构建）：补了 Python 头文件和
   `python3-config` 后仍然在 uWSGI core 编译阶段失败；
2. Alpine v3.20 预编译 `uwsgi 2.0.25.1 + uwsgi-python3`：从 APK
   提取 binary/plugin/lib 后，`uwsgi --version` 直接 `Segmentation fault`
   （exit 139）。

因此当前推荐 gunicorn。内核侧原本缺的 AF_UNIX `socketpair()` 和
`eventfd2` 已在 2026-12 补齐（`ENOSYS` 不再是阻塞点），但 uWSGI 仍然在
`--version` 阶段 SIGSEGV，属于它自身的 musl/内核兼容性问题，不能只靠
pip 安装；要继续需要单独调这个二进制。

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
