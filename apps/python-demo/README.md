# Python demo: Flask + nginx static

`flask_app.py` 是一个不依赖数据库的小 Flask 应用，默认监听
`0.0.0.0:8000`（QEMU `run-net` 的 hostfwd `18000 -> guest:8000`）。

接口：

- `/`：HTML 页面
- `/api/info`：版本 / 主机名 / 进程信息
- `/api/time`：unix + monotonic 时间
- `/api/echo`：POST JSON/文本回显
- `/healthz`：健康检查

启动：

```sh
python3 /root/daemonize.py /tmp/flask.log /usr/bin/python3 /root/flask_app.py
```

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
