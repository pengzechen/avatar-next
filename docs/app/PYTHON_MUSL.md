# Native musl Python 3 on Avatar OS

Avatar OS 可以在 guest 里直接跑 **Python 3.12.13**，三架构都验证过：

| 架构 | `python3 --version` | 标准库示例 | C 模块 |
|---|---|---|---|
| aarch64 | 3.12.13 | 通过 | ctypes/sqlite3/zlib/ssl/socket/hashlib |
| riscv64 | 3.12.13 | 通过 | 同上 |
| x86_64 | 3.12.13 | 通过 | 同上 |

Python 来自 Alpine Linux v3.20 的 **musl 原生构建**，没有 glibc；
`/usr/bin/python3` 动态链接 `/lib/ld-musl-<arch>.so.1`，标准库在
`/usr/lib/python3.12`。

---

## 一、构建 Python rootfs

一条命令：

```bash
make PLATFORM=qemu-virt-aarch64 SMP=4 PYTHON_DEV=1 kernel rootfs
make PLATFORM=qemu-virt-riscv64 SMP=4 PYTHON_DEV=1 kernel rootfs
make PLATFORM=qemu-virt-x86_64  SMP=4 PYTHON_DEV=1 kernel rootfs
```

`PYTHON_DEV=1` 会调用
[`tools/make_python_dev_overlay.sh`](../../tools/make_python_dev_overlay.sh)
生成 `build/python-dev-<arch>/`（约 50 MiB），再合并进 rootfs 的 `/usr`、
`/lib`，并安装 `/root/hello.py`。

也可以分两步：

```bash
make PLATFORM=qemu-virt-aarch64 python-dev
PYTHON_DEV_ROOTFS=build/python-dev-aarch64 make PLATFORM=qemu-virt-aarch64 rootfs
```

首次构建需要网络访问 `dl-cdn.alpinelinux.org`；已生成
`build/python-dev-<arch>/` 时直接复用，`PYTHON_DEV_FORCE=1` 可强制重拉。

---

## 二、在 guest 里跑

```sh
python3 --version
# Python 3.12.13

python3 /root/hello.py
# hello from Python 3.12.13

python3 -c 'import sys, json, math; print(sys.platform, json.dumps({"ok": True}), math.sqrt(9))'
```

常用模块已包含：`ctypes`、`sqlite3`、`zlib`、`ssl`、`socket`、`hashlib`。
`python3 -m json.tool`、`http.server` 这类标准库工具也能用：

```sh
python3 -m http.server 8000
```

---

## 三、预构建镜像

本工作区把三份 Python rootfs 镜像放在仓库外
`../test_imgs/python/rootfs-<arch>-python.img`，含 README/SHA256SUMS，
`make clean` 不会清掉。

镜像里**没有** GCC/G++，也**没有** pip：
- 需要编译 C/C++ 时用 `../test_imgs` 的 GCC 镜像，或单独构建
  `GCC_DEV=1` rootfs；
- 需要 pip 时可在有网环境给 overlay 加 `py3-pip`，再合并进 rootfs。

---

## 四、实现方式

和 GCC overlay 相同：

- 用 x86_64 的 `apk-tools-static`，以 `--root <overlay> --arch <target>
  --no-scripts` 安装 Alpine 的 `python3` 包；
- 只把 overlay 的 `/usr`、`/lib` 合并进 rootfs，Alpine 的 `/etc`、
  `/var` 不覆盖 Avatar 自己的文件；
- 依赖（libssl3、libffi、zlib、sqlite-libs、readline、ncurses 等）由
  `apk` 自动解析，体积约 50 MiB。

这样不需要在 guest 里跑 CPython 的交叉编译/bootstrapping，也不需要
glibc；Python 包本身就是 musl 原生二进制。

---

## 五、已知限制

- 没有 pip / venv 预装；`ensurepip` 不可用。
- 没有 CA 证书包：`ssl` 能 import、能发起 TLS，但 `urllib` 访问 HTTPS
  时证书校验可能失败。需要时把 `ca-certificates` 的 `/etc/ssl/certs`
  打进 rootfs。
- 没有 GCC/G++（见上面的镜像说明）；Python C 扩展的编译需要另装 GCC。
- 动态链接 musl；把 Python 拷到别的 rootfs 时记得同时带
  `/lib/ld-musl-<arch>.so.1` 和 `/usr/lib/python3.12`。
