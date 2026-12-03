# Native musl Python 3 on Avatar OS

Avatar OS 可以在 guest 里直接跑 **Python 3.12.13 + pip 25.0.1**，三架构都验证过：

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
生成 `build/python-dev-<arch>/`（约 60 MiB，含 pip/CA 证书），再合并进
rootfs 的 `/usr`、`/lib`，安装 `/root/hello.py`，并合并 `/etc/ssl` 证书。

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

pip 已预装：

```sh
pip --version
# pip 25.0.1 from /usr/lib/python3.12/site-packages/pip (python 3.12)

pip install --no-index /path/to/demo_pkg-1.0-py3-none-any.whl
python3 -c 'import demo_pkg; print(demo_pkg.VALUE)'
```

纯 Python wheel 可以离线安装；首次 `pip` 启动在 TCG 下约 30 秒，
安装一个小 wheel 约 1-2 分钟（KVM 会快很多）。

---

## 三、预构建镜像

本工作区把三份 Python rootfs 镜像放在仓库外
`../test_imgs/python/rootfs-<arch>-python.img`，含 README/SHA256SUMS，
`make clean` 不会清掉。

镜像里**没有** GCC/G++（pip 已包含）：
- 需要编译 C/C++/Python C 扩展时用 `../test_imgs` 的 GCC 镜像，或单独构建
  `GCC_DEV=1` rootfs；
- 预构建镜像已经带 pip 和 CA 证书。

---

## 四、实现方式

和 GCC overlay 相同：

- 用 x86_64 的 `apk-tools-static`，以 `--root <overlay> --arch <target>
  --no-scripts` 安装 Alpine 的 `python3` 包；
- 只把 overlay 的 `/usr`、`/lib` 合并进 rootfs，Alpine 的 `/etc`、
  `/var` 不覆盖 Avatar 自己的文件；
- 依赖（libssl3、libffi、zlib、sqlite-libs、readline、ncurses 等）由
  `apk` 自动解析，体积约 60 MiB；
- pip 来自 `ensurepip` 自带的 `pip-25.0.1-py3-none-any.whl`，直接解包到
  `site-packages` 并生成 `/usr/bin/pip3`（`pip` 符号链接）。没有用
  `py3-pip` 包（Alpine v3.20 main 里没有与 Python 3.12 匹配的版本）；
- 同时装 `ca-certificates-bundle`，把 `/etc/ssl` 合并进 rootfs，供 pip/ssl
  访问 HTTPS。

这样不需要在 guest 里跑 CPython 的交叉编译/bootstrapping，也不需要
glibc；Python 包本身就是 musl 原生二进制。

---

## 五、已知限制

- 没有 venv/`ensurepip` 入口；pip 本身已预装，纯 Python wheel 可安装。
- 没有 GCC/G++、`python3-dev`（见上面的镜像说明）；编译 Python C 扩展
  需要另装 GCC/headers。
- **`pip install` 依赖 VFS rename 覆盖修复**：lwext4 原实现遇到目标已存在
  会返回 `EEXIST`，pip 的 `os.replace(INSTALLER.tmp, INSTALLER)` 会失败。
  `fs/vfs/vfs.c` 现在补了“目标存在时先 unlink/rmdir 再 rename”的 POSIX
  语义；旧内核上 pip 会报 `FileExistsError` / `OSError`。
- **Python `subprocess` + `PIPE` 目前会 EBADF**（内核/`_posixsubprocess`
  的 fd 问题，待查）。因此 `pip` 的 musllinux 标签探测已在 overlay 里
  改成固定 `musl 1.2`；依赖 `subprocess.PIPE` 的包/`pip` 构建 sdist 可能
  失败。纯 wheel 安装不受影响。
- 从 PyPI 在线安装还需要 guest 有可用的 DNS/默认路由；QEMU user-net 的
  静态 192.168.7.1 配置默认没有外网路由，本地 wheel 是可靠路径。
- 没有 CA 证书问题：`ca-certificates-bundle` 已合并，`ssl` 能加载 118 个
  CA；但 DNS/路由不通时仍连不上 PyPI。
- 动态链接 musl；把 Python 拷到别的 rootfs 时记得同时带
  `/lib/ld-musl-<arch>.so.1` 和 `/usr/lib/python3.12`。
