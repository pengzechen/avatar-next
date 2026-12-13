# BusyBox 支持矩阵（Avatar OS）

> 这份文档回答一个问题：**在 Avatar OS 上，busybox 的哪些命令是承诺可用的？**
>
> 唯一事实来源是 [`apps/busybox.applets`](../apps/busybox.applets)：busybox 的
> `.config`、rootfs 的 `/bin`,以及本文的表格都由它生成/校验
> （`make busybox` → `tools/build_busybox.sh` → `tools/gen_busybox_config.py`）。
> 不在清单里的 applet **根本不会编进二进制**，敲了就是 `not found`，
> 而不是"命令成功了、但什么都没做"。

## 怎么核对

```bash
# 宿主编译器（三架构；只用 x86_64 就传 x86_64）
tools/build_busybox.sh

# guest 里逐个跑功能用例（需要 pty 的两个用例要 ssh -tt）
sh /bin/busybox-smoke        # rootfs 自带；或把 tools/busybox_smoke.sh 拷进去
```

`tools/busybox_smoke.sh` 对清单里的**每个** applet 都有一条功能用例
（不是 `--help`）。当前基线：**83/83 PASS**。清单里出现没有用例的 applet
会记 `SKIP` 并非零退出 —— 白名单不允许"没验证过"的条目。

```
SUMMARY: PASS=83 FAIL=0 SKIP=0 total=83
```

## 支持的 applet（83）

| 类别 | applet |
|---|---|
| shell / 测试 | `busybox` `sh` `ash` `[` `[[` `test` `true` `false` `echo` `printf` `pwd` |
| 文件 | `ls` `cat` `cp` `mv` `rm` `mkdir` `rmdir` `chmod` `chown` `touch` `stat` `install` `mktemp` `dd` `sync` |
| 文本 | `grep` `sed` `awk` `head` `tail` `sort` `uniq` `tr` `cut` `wc` `od` `tee` `comm` `cmp` `diff` `paste` `seq` `expr` `xargs` `find` `basename` `dirname` `which` |
| 校验/编码 | `md5sum` `sha256sum` `base64` |
| 归档 | `tar` `gzip` `gunzip` |
| 进程 / 系统 | `ps` `kill` `free` `uptime` `uname` `id` `hostname` `whoami` `date` `sleep` `timeout` `env` `printenv` `mount` `umount` `du` `less` `more` `vi` `tty` `stty` `clear` |
| 网络 | `ip` `ifconfig` `ping` `nc` `wget` `route` |

要点：

- `chmod` / `chown` / `touch` 是**真实生效**的（写回 ext4 inode），不是 no-op。
  `touch` 依赖 2026-12 实现的 `utimensat`（支持 `-t`/`-d`/`-a`/`-m`/`-c`）。
- `mount` / `umount` **真正生效**（2026-12）：`mount -t ext4 /test.img /mnt/t`
  挂载 ext4 镜像文件，`umount /mnt/t` 卸载。内核 mount(2) 直接接受文件源
  （文件后端 loop 块设备，见 `docs/LWEXT4.md`「动态挂载」），所以 busybox
  的 `FEATURE_MOUNT_LOOP` 已关闭 —— 不需要 /dev/loop-control。
  `mount` 不带参数仍读 `/proc/mounts`（现在是动态生成，能看到 loop 挂载）。
- `ps` / `free` / `du` 读的是内核的 `/proc` 子集，见 `fs/pseudofs/`。
- `ip` / `route` 走 rtnetlink；`ifconfig` 走老的 AF_INET socket ioctl
  （`SIOCGIFCONF` 一套，实现在 `kernel/linux/net/ifioctl.c`），两者数据同源。
  `ifconfig` **只读**：改地址/掩码/up-down 的 `SIOCS*` 返回 `EOPNOTSUPP`
  （"Operation not supported"），不会假装成功；写路径目前只有 rtnetlink
  的默认路由。
- `netstat` 需要 `/proc/net/{tcp,udp,...}`，内核还没有 → 不在清单里
  （`/proc/net/dev` 已提供，供 ifconfig 显示接口）。
- `vi` / `less` / `more` 是交互式命令，用 `ssh -tt` 登录后使用。

## 明确不支持（及原因）

这些命令**没有编进** busybox。不要期待 `not found` 之外的行为：

| applet | 内核缺口 |
|---|---|
| `ln`（硬链接/符号链接） | `link` 返回 EPERM（dropbear 依赖这个返回值做回退）；`symlink` 返回 ENOSYS |
| `readlink` / `realpath` | 依赖符号链接；内核不能创建符号链接 |
| `mkfifo` / `mknod` | FIFO 类型没有真正落到 inode（创建出来是普通文件）；`mknod` 只接受 S_IFIFO |
| `df` | `statfs` 能返回数据，但 `df` 拿 `/proc/mounts` 找不到 "/" 挂载项 |
| `netstat` | 没有 `/proc/net/{tcp,tcp6,...}` |
| `dmesg` | 没有 `syslog(2)` |
| `nproc` | `sched_getaffinity` 未实现（返回 ENOSYS） |
| `init` / `login` / `getty` / `cron*` / `httpd` / `telnetd` / `ftpd` / `insmod` 类 | 没有对应用户态服务模型（服务用 dropbear/redis/nginx 独立程序） |

**为什么不干脆留下静态桩**：以前 `chmod`/`chown`/`symlink`/`utimensat` 被翻译成
"静默返回 0"，`touch`、`chmod`、`ln -s` 都报成功、实际什么都没做。这比
`not found`/`ENOSYS` 更糟 —— 脚本和用户都会以为操作生效了。现在内核里
未实现的 syscall 一律返回 `ENOSYS`（msync/sigaltstack 这类无副作用的兼容桩
除外），配合本表，失败是**看得见**的。

## 加一个 applet

1. 确认它依赖的 syscall 已支持（`docs/SYSCALL_IMPLEMENTATION.md`）；
2. 在 `apps/busybox.applets` 加一行；
3. 在 `tools/busybox_smoke.sh` 的 `test_applet()` 里补一条**功能**用例；
4. `tools/build_busybox.sh <arch>` 重编，`make rootfs` 重做镜像，guest 里
   跑 `sh /bin/busybox-smoke` 全绿。

`gen_busybox_config.py` 会校验清单里的每个名字都能在 busybox 源码里找到对应
`CONFIG_*` 符号，找不到直接报错退出 —— 打错名字不会静默漏编。

## 实现备忘

- 只改 `.config`，**不改 busybox 源码**：以后升级 1.37.x → 更高版本只需要换
  `tools/bins.manifest` 里的 tarball sha256 + 重跑脚本。
- 编译静态、**非 PIE**（`EXTRA_CFLAGS=-fno-pie EXTRA_LDFLAGS=-no-pie`）：
  musl 交叉 gcc 默认产出 static-PIE，而 static-PIE 启动时的自举重定位在
  Avatar 上会 SIGSEGV；普通静态可执行文件没有这一步。
- 产物体积约 530 KB（83 applet，strip 后更小）；`make_rootfs.sh` 在 `/bin`
  下用硬链接安装，不额外占镜像空间，并把清单装到 `/etc/busybox.applets`。
