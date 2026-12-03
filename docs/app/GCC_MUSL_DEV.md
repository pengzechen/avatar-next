# Native GCC/G++ + musl C/C++ development on Avatar OS

Avatar OS 现在可以直接在 guest 里用 **GCC/G++ 13.2.1 + musl** 编译 C/C++ 程序，
三个架构都验证过：

| 架构 | `gcc/g++ --version` | C hello | C++ hello（iostream/vector/string） | C++ 异常/线程 |
|---|---|---|---|---|
| aarch64 | 13.2.1 | 通过 | 通过 | 通过 |
| riscv64 | 13.2.1 | 通过 | 通过 | 异常通过 |
| x86_64 | 13.2.1 | 通过 | 通过 | 异常通过 |

这里**没有 glibc**：工具链是 Alpine Linux v3.20 的 musl 原生构建，
`/lib/ld-musl-<arch>.so.1` + musl headers/libs 一起装进 rootfs。

> 旧的 [`RISCV64_MUSL_DEV_ROOTFS.md`](RISCV64_MUSL_DEV_ROOTFS.md) 用的是
> TinyCC（体积小、只覆盖简单 C）。需要完整 GCC/binutils/make 时用本文的
> overlay；两者不要同时装。

---

## 一、构建 rootfs

一条命令（首次会从 Alpine 仓库下载约 150 MiB 包，之后走本地缓存）：

```bash
make PLATFORM=qemu-virt-aarch64 SMP=4 NGINX_TEST=1 GCC_DEV=1 kernel rootfs
make PLATFORM=qemu-virt-riscv64 SMP=4 NGINX_TEST=1 GCC_DEV=1 kernel rootfs
make PLATFORM=qemu-virt-x86_64  SMP=4 NGINX_TEST=1 GCC_DEV=1 kernel rootfs
```

`GCC_DEV=1` 会调用 [`tools/make_gcc_dev_overlay.sh`](../../tools/make_gcc_dev_overlay.sh)
生成 `build/gcc-dev-<arch>/`，再合并进 rootfs 的 `/usr`、`/lib`：

```text
/usr/bin/gcc, /usr/bin/cc, /usr/bin/as, /usr/bin/ld, /usr/bin/ar, /usr/bin/make
/usr/lib/gcc/<triple>/13.2.1/cc1, libgcc.a, crtbegin.o
/usr/include/...                  # musl headers
/usr/lib/libc.a, crt1.o, ...
/lib/ld-musl-<arch>.so.1
/lib/libc.musl-<arch>.so.1
```

也可以分两步：

```bash
make PLATFORM=qemu-virt-aarch64 gcc-dev
GCC_DEV_ROOTFS=build/gcc-dev-aarch64 make PLATFORM=qemu-virt-aarch64 rootfs
```

`GCC_DEV=1` 的 rootfs 比普通镜像大约多 **200 MiB**（C++ 比纯 C 多约
50 MiB）。x86_64 平台原来 256 MiB 的 rootfs 已经扩到 384 MiB；
aarch64/riscv64 保持 384 MiB。实测镜像剩余空间约 75 MiB（aarch64）/
120 MiB（riscv64）/ 100 MiB（x86_64），编译大项目时可以再调大
`platform.conf` 的 rootfs `size`/`mb`。

已经生成过 `build/gcc-dev-<arch>/` 时会直接复用，不再访问网络；需要强制
重新下载时：

```bash
GCC_DEV_FORCE=1 make PLATFORM=qemu-virt-aarch64 gcc-dev
```

---

## 二、在 guest 里编译

启动 QEMU（nginx 不是必须的；这里只是沿用 `run-net` 的端口）：

```bash
make PLATFORM=qemu-virt-aarch64 SMP=4 NGINX_TEST=1 GCC_DEV=1 run-net
ssh -p 2222 root@127.0.0.1
```

guest 里：

```sh
gcc --version
cat > hello.c <<'EOF'
#include <stdio.h>
int main(void) {
    printf("hello gcc\n");
    return 0;
}
EOF
gcc hello.c -o hello
./hello
```

`cc` 等价于 `gcc`（Alpine 的 `/usr/bin/cc -> gcc`）；C++ 用 `g++`。

`GCC_DEV=1` 生成的 rootfs 还会把仓库里的
[`apps/gcc-demo/`](../../apps/gcc-demo) 装到 `/root/demo`，开箱即可验证：

```sh
cd /root/demo
make
./hello
./hello++
make clean
```

`hello` 是 C（gcc），`hello++` 是 C++（g++，iostream/vector/string）。

本工作区另外把三份预构建镜像放在了仓库外的
`../test_imgs/rootfs-<arch>-gcc.img`（含 GCC/G++/make 和 `/root/demo`），
`make clean` 不会清掉；用法见该目录的 `README.md`。

多文件 + make 也可以：

```sh
mkdir -p /tmp/proj && cd /tmp/proj
cat > Makefile <<'EOF'
CC = gcc
CFLAGS = -O2 -Wall
all: app
app: main.o util.o
	$(CC) $(CFLAGS) -o $@ $^
%.o: %.c
	$(CC) $(CFLAGS) -c $<
clean:
	rm -f *.o app
EOF
...
make
./app
```

---

## 三、实现方式（为什么不自己 build 一套 GCC）

- host 上的 `aarch64-linux-musl-gcc` 是 **x86_64 host 交叉编译器**，不能
  在 aarch64/riscv64 guest 里跑；要 native 只能 Canadian cross 或直接拿
  target 原生包。
- Alpine 的 `gcc`/`binutils`/`musl-dev` 正是 target 原生的 musl 构建，
  `apk` 支持在 x86_64 host 上 `--arch <target>` 安装，不执行 post-install
  script，纯粹解包。这样不用在 guest 里跑几小时的 GCC bootstrap。
- `apk-tools-static` 也是 x86_64 static 二进制，只在 host 上用。

脚本只把 overlay 的 `/usr`、`/lib` 合并进 rootfs；Alpine 的 `/etc`、
`/var`、`/bin` 不会覆盖 Avatar 自己的文件。

---

## 四、已知限制

- 工具链包含 `gcc` + `g++` + `libstdc++`/`libstdc++-dev`，C 和 C++ 都可用。
  C++ 异常（`throw/catch`）和 `std::thread` 已在 aarch64 验证；riscv64/x86_64
  验证了异常。
- 目前没有 `libstdc++` 的调试版、`libc++`、Boost 等额外库。
- 没有 `pkg-config`、autoconf/automake/cmake。使用 `./configure` 的项目
  可能缺这些工具；纯 Makefile 项目可直接编译。
- 编译产物默认是 **动态链接 musl**（`/lib/ld-musl-<arch>.so.1`）。要静态
  链接加 `-static`；musl 的 `libc.a` 已随 `musl-dev` 安装。
- `gcc` 运行时依赖 `/tmp` 可写（cc1/as/ld 的临时文件），rootfs 已提供。
- 首次 `GCC_DEV=1` 构建需要网络访问 `dl-cdn.alpinelinux.org`。离线环境
  可以先用有网机器生成 `build/gcc-dev-<arch>/` 再拷过来。
