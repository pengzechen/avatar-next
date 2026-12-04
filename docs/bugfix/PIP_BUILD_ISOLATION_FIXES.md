# pip 安装源码包（build isolation）的四连修

`pip install dddd`（737B sdist）会走 pip 的 build isolation：启动一个
子进程，在其中下载/安装 setuptools，再运行 `prepare_metadata_for_build_wheel`。
这条链在 Avatar 上连续踩了四个独立问题：

```
ERROR: [Errno 9] Bad file descriptor while executing pip subprocess ...
ERROR: [Errno 36] Filename too long: .../licenses
error: [Errno 38] Function not implemented: .../dddd.egg-info/SOURCES.txt
```

## 1. `[Errno 9]`：pipe fd 的 fstat

Python `subprocess` 在 **fork 之前** 就会 `io.open(c2pread, 'rb')`，而
`io.open(fd)` 会先 `fstat(fd)`。内核的 `fstat_handler` 对 pipe fd 走了
`vfs_stat_file()`，但 `pipe_ops` 没有 `stat` 回调，于是返回 EBADF。

修复：`kernel/linux/fs/file/file_stat.c` 对 `VFS_FILE_PIPE` 合成一个
`S_IFIFO | 0666` 的合法 stat。

## 2. `Filename too long`：路径被硬编码截到 127

`kernel/linux/fs/path/path.c:follow_symlinks()` 里写死了：

```c
while (out[n] && n < 127) ...
for (k = 0; k <= slash && k < 126; k++) ...
```

这不是“符号链接太长”，而是**每个绝对路径**都被截到 127 字节。pip 的
`/tmp/pip-build-env-*/overlay/lib/python3.12/site-packages/setuptools/_vendor/...`
正好超过 127。

修复：

- `follow_symlinks()` 改用 `sizeof(cur)`/`outsz`，不再写死 127；
- VFS 路径缓冲从 128 扩到 512：`vfs_file_t.path`、`fd_obj.path`、
  `resolve_path()`、各 syscall 的 `abspath[]`；
- `resolve_path_at()` 内部用 `copy_string_from_user()` 把用户路径按页拷进
  内核（同时满足“syscall 用户指针不得裸解引用”的规则），调用方不再自己
  准备 `kpath`。

注意：`TASK_CWD_LEN` 仍是 128（cwd 本身限长），这里扩的是单次路径参数。

## 3. `[Errno 38]` 之一：x86_64 `renameat2` 没映射

x86_64 的 `renameat2` 是 **316**，而内部归一化号是 **276**（aarch64/
riscv64 号）。`x86_translate_syscall()` 漏了 316，落到 `default: ENOSYS`。
setuptools 建 `dddd.egg-info.__bkp__` 时用 `os.rename`/`os.replace`，于是
每个文件都报 ENOSYS。

修复：x86 翻译表加 `case 316 → LINUX_SYS_RENAMEAT2`。

## 4. `[Errno 38]` 之二：xattr 返回 ENOSYS

`shutil.copytree(..., symlinks=True)` 的 `copy2` → `copystat` 会调用
`os.listxattr()`。内核没有 xattr 存储，xattr 号全部未实现 → ENOSYS；
`shutil` 只忽略 **ENOTSUP/ENODATA**，ENOSYS 会让 copytree 整体失败。

修复：x86_64 xattr 号 188..199 映射到内部号 `0x7FFFFF00`，主 switch 统一
返回 **-ENOTSUP**。`os.listxattr()` 现在报 “Not supported”，shutil 会静默
跳过 xattr 复制。

## 验证

x86_64 guest：

```bash
pip install dddd
```

输出走到：

```
Installing build dependencies: finished with status 'done'
Preparing metadata (pyproject.toml): finished with status 'done'
Building wheel for dddd (pyproject.toml): finished with status 'done'
Successfully built dddd
Successfully installed dddd
```

此外 `python3 -c 'subprocess.check_output(["/bin/echo","hi"])'` 正常；
`os.listxattr("/tmp")` 返回 ENOTSUP 而不是 ENOSYS。
