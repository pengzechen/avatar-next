# lwext4 集成文档

## 概述

[lwext4](https://github.com/gkostka/lwext4) 是一个轻量级 ext2/3/4 文件系统库，专为裸机和嵌入式环境设计。本文档描述如何在 Avatar OS 中使用它。

---

## 目录结构

```
fs/ext4/
├── lwext4/                   # lwext4 核心源码（first-party，BSD-3-Clause）
│   ├── src/
│   └── include/
└── port/                     # 裸机移植层（本项目代码）
    ├── libc_shim/            # lwext4 专用 libc shim（-nostdinc 裸机环境）
    │   ├── stdint.h          # → include/types.h
    │   ├── stddef.h          # → include/types.h + __builtin_offsetof
    │   ├── stdbool.h         # → include/types.h
    │   ├── stdarg.h          # → include/arg.h
    │   ├── stdlib.h          # 空存根（malloc 由配置重定向）
    │   └── inttypes.h        # PRIu64/PRId64 等格式化宏
    ├── generated/
    │   └── ext4_config.h     # 裸机配置文件
    ├── kmalloc.c             # 静态堆内存分配器
    └── libc_stub.c           # 缺失 libc 函数的实现（qsort）
```

---

## 移植配置（`fs/ext4/port/generated/ext4_config.h`）

| 配置项 | 值 | 说明 |
|---|---|---|
| `CONFIG_HAVE_OWN_ERRNO` | 1 | 使用 lwext4 内置错误码，不依赖 `<errno.h>` |
| `CONFIG_HAVE_OWN_OFLAGS` | 1 | 使用内置文件标志（`O_RDONLY` 等），不依赖 `<fcntl.h>` |
| `CONFIG_DEBUG_PRINTF` | 0 | 禁用调试输出，不依赖 `<stdio.h>` |
| `CONFIG_DEBUG_ASSERT` | 0 | 禁用 assert 输出，不依赖 `<stdio.h>` |
| `CONFIG_HAVE_OWN_ASSERT` | 1 | 使用空断言，不依赖 `<assert.h>` |
| `CONFIG_USE_USER_MALLOC` | 1 | `ext4_malloc/free` 重定向到 `ext4_user_*` 函数 |
| `CONFIG_BLOCK_DEV_ENABLE_STATS` | 0 | 关闭块设备统计（减少内存占用）|
| `CONFIG_JOURNALING_ENABLE` | 1 | 启用 journaling（ext3/4）|
| `CONFIG_EXTENTS_ENABLE` | 1 | 启用 extent 树（ext4）|
| `CONFIG_BLOCK_DEV_CACHE_SIZE` | 64 | 块缓存个数（每块 = fs block size）。见下面「性能调优」 |

---

## 内存分配器（`fs/ext4/port/kmalloc.c`）

使用一个 **静态堆 + first-fit free-list** 分配器，不依赖操作系统的任何内存服务。

- **堆大小**：默认 **1 MB**（`LWEXT4_HEAP_SIZE`），通过编译选项调整：
  ```makefile
  LWEXT4_CFLAGS += -DLWEXT4_HEAP_SIZE=<字节数>
  ```
- **接口**：`ext4_user_malloc` / `ext4_user_calloc` / `ext4_user_realloc` / `ext4_user_free`
- **线程安全**：当前实现不含锁，若需多线程访问文件系统，应在外层加锁。

### 性能调优（2026-12）：bcache 8 → 64，堆 512KB → 1MB

**症状**：guest 里 `pip`（以及任何大量 import/stat 的程序）比 `gcc` 慢一个
数量级；`pip --version` 要 4.1s，而 `gcc --version` 只要 20ms。

**根因**：路径查找在 lwext4 里是**逐目录线性扫描**，而 `stat` 一次要做 3 次
完整路径查找（`ext4_mode_get` + `ext4_raw_inode_fill` + `ext4_fopen2`）。
Python import 每个模块都要 open/stat，单次 stat 耗时 ≈ 路径上目录项总数 ×
3.5µs。原来 bcache 只有 **8 块**（8×4KB = 32KB），一次路径查找就要碰目录块 +
inode 块 + extent 块，反复 stat 时缓存一直抖动，几乎每次都要回 virtio-blk
读盘。

**实测**（x86 guest，镜像 1GB，根目录 200 项）：

| 指标 | cache=8 | cache=64 |
|---|---|---|
| `pip --version` | 4.1 s | **1.1 s** |
| stat `/usr/lib/python3.12/encodings/utf_8.py` | 1639 µs | **248 µs** |
| stat `.../pip/_vendor/rich/console.py` | 2529 µs | **371 µs** |
| open `/usr/lib/python3.12/typing.py` | 794 µs | **136 µs** |
| 顺序读 1023 个 `.py` | ~4.1 s | **0.9 s** |

**为什么不是更大**：块缓存每块 4KB，128 块 = 512KB，正好等于原来的静态堆
大小 —— 堆会被吃穿，`ext4_buf_alloc` 返回 NULL，而 readdir 路径**不会把
这个失败上抛**，表现是目录只列出前一半（`ls` 看不到 `tokenize.py`、
`pip/_vendor` 整块消失、`python3 -c 'import email'` 报 module not found）。
这个"静默读半截"比慢更危险，所以缓存放大的同时必须给堆留余量：现在
64 块（256KB）+ 1MB 堆。实测 128 块（1MB 堆）相对 64 块没有进一步收益
（工作集已经装得下）。

**后续可做的**：`fill_stat_from_ext4` 的 3 次路径查找可以合并成一次
（新增一个 lwext4 `ext4_stat(path, &ino, &mode, &size)`），预计还能再省
2~3 倍 stat 时间；但那是接口改动，这次先不动。

---

## SMP 与全局串行化

lwext4 的块缓冲缓存（bcache，LRU 是一棵全局红黑树）和 journal 没有内部
同步；FatFs 也不是线程安全的，而且两者共用同一个 `ext4_blockdev`。所以内核
里所有 lwext4 / FatFs 调用都由 `include/fs/fs_lock.h` 的同一把可重入锁串起来。

- **每次 API 调用**：`fs/ext4/port/fs_lock.c` 用链接期 `--wrap=<sym>` 把所有
  公开 API 的引用改道到 `__wrap_<sym>`，进去先拿锁。调用点零改动。
- **跨多次调用**（`f_stat`+`f_open`、整个 `readdir` 循环等）：调用方显式用
  `fs_global_lock()` / `fs_global_unlock()`。
- **两份清单必须一致**：`mk/vendor.mk` 的 `LWEXT4_WRAP_SYMS`（决定
  `-Wl,--wrap=` 参数）和 `fs_lock.c` 的 `FS_WRAP(...)` 表。漏一个符号不会
  报错，只会让那条路径没锁 —— 2026-12 aarch64 SMP 的 bcache 红黑树崩溃就是
  因为 `ext4_mode_set` 漏在两份清单之外。
- **构建期检查**：`make ... kernel` 会在链接前跑 `check-lwext4-wrap`
  （`tools/check_lwext4_wraps.sh`），用 `nm` 核对第一方目标文件引用的每个
  lwext4 全局符号都在清单里，并打印调用它的 `.o`。

早期启动（`fs_init` / `ext4_mount`，调度器还不存在）用自旋锁 + 关本核中断；
`task_init()` 调 `fs_lock_enable_sleeping()` 之后切换成睡眠 mutex。锁内不要
打 `KLOG`（UART 锁与 FS 锁的获取顺序会引入跨核死锁风险）。

---

## Makefile 集成

`make ARCH=<arch> kernel` 会自动编译并链接 lwext4，无需额外步骤。

相关变量（在 Makefile 中定义）：

```makefile
LWEXT4_DIR       := fs/ext4/lwext4           # lwext4 源码目录
LWEXT4_PORT_DIR  := fs/ext4/port               # 移植层目录
LWEXT4_LIBC_SHIM := fs/ext4/port/libc_shim     # lwext4 libc shim 头目录

LWEXT4_OBJS     # 所有 lwext4/src/*.c 的目标文件
LWEXT4_PORT_OBJS # kmalloc.o + libc_stub.o
```

lwext4 使用专用的 `LWEXT4_CFLAGS`（在通用 `CFLAGS` 基础上追加 `-I` 路径和配置宏，并用 `-w` 屏蔽第三方代码警告）。

---

## 使用 lwext4

### 1. 实现块设备接口

lwext4 通过 `ext4_blockdev_iface` 结构体抽象底层存储，需要实现以下四个函数：

```c
#include <ext4.h>
#include <ext4_blockdev.h>

static int my_open(struct ext4_blockdev *bdev)
{
    /* 初始化设备，填写块大小和块数 */
    bdev->bdif->ph_bsize  = 512;          /* 物理块大小（字节）*/
    bdev->bdif->ph_bcnt   = DISK_BLOCKS;  /* 总块数 */
    bdev->bdif->ph_bbuf   = bdev->bdif->ph_bbuf; /* 已由宏分配 */
    return EOK;
}

static int my_bread(struct ext4_blockdev *bdev, void *buf,
                    uint64_t blk_id, uint32_t blk_cnt)
{
    /* 从块 blk_id 开始读取 blk_cnt 个块到 buf */
    memcpy(buf, disk + blk_id * 512, blk_cnt * 512);
    return EOK;
}

static int my_bwrite(struct ext4_blockdev *bdev, const void *buf,
                     uint64_t blk_id, uint32_t blk_cnt)
{
    memcpy(disk + blk_id * 512, buf, blk_cnt * 512);
    return EOK;
}

static int my_close(struct ext4_blockdev *bdev)
{
    return EOK;
}
```

### 2. 注册块设备并挂载

```c
#include <ext4.h>

/* 声明块设备（宏自动分配内部缓冲区）*/
EXT4_BLOCKDEV_STATIC_INSTANCE(my_bdev, 512, DISK_BLOCKS,
                               my_open, my_bread, my_bwrite, my_close,
                               0, 0);

void fs_init(void)
{
    int rc;

    /* 注册块设备 */
    rc = ext4_device_register(&my_bdev, "sda");
    if (rc != EOK) { /* 处理错误 */ return; }

    /* 挂载到 /mnt/ext4/ */
    rc = ext4_mount("sda", "/mnt/ext4/", false);
    if (rc != EOK) { /* 处理错误 */ return; }
}
```

### 3. 文件操作示例

```c
#include <ext4.h>

void fs_demo(void)
{
    ext4_file f;
    int rc;
    size_t bw;

    /* 写文件 */
    rc = ext4_fopen(&f, "/mnt/ext4/hello.txt", "w+");
    if (rc == EOK) {
        ext4_fwrite(&f, "Hello, Avatar OS!\n", 18, &bw);
        ext4_fclose(&f);
    }

    /* 读文件 */
    char buf[64] = {0};
    size_t br;
    rc = ext4_fopen(&f, "/mnt/ext4/hello.txt", "r");
    if (rc == EOK) {
        ext4_fread(&f, buf, sizeof(buf) - 1, &br);
        ext4_fclose(&f);
    }

    /* 目录操作 */
    ext4_dir dir;
    ext4_direntry *de;
    rc = ext4_dir_open(&dir, "/mnt/ext4/");
    if (rc == EOK) {
        while ((de = ext4_dir_entry_next(&dir)) != NULL)
            /* 遍历目录项 */;
        ext4_dir_close(&dir);
    }
}
```

### 4. 卸载

```c
ext4_umount("/mnt/ext4/");
ext4_device_unregister("sda");
```

---

## 动态挂载（`mount test.img` / `umount`）

2026-12 起 `mount(2)` / `umount2(2)` 是真实现，可以在 guest 里挂载一个
**ext4 镜像文件**：

```sh
mkdir -p /mnt/t
mount -t ext4 /test.img /mnt/t      # busybox mount
ls /mnt/t
umount /mnt/t
```

### 组成

| 文件 | 作用 |
|---|---|
| `fs/ext4/port/loop.c` | 文件后端 loop 块设备：把镜像文件包成 `ext4_blockdev`，`bread/bwrite` 直接 `vfs_pread/pwrite`，不整体拷贝到内存 |
| `kernel/linux/fs/mount.c` | `mount(2)` / `umount2(2)` 处理：路径解析、loop attach、`ext4_device_register` + `ext4_mount`、VFS 动态挂载项 |
| `fs/vfs/vfs.c` | 动态挂载表（`vfs_mount_add_ext4` / `vfs_mount_remove` / `vfs_mount_get_bdev`）和 `/proc/mounts` 生成（`vfs_list_mounts`） |
| `fs/ext4/port/fs_lock.c` | 睡眠路径按 `task_current()` 做**可重入**：loop 的 bread/bwrite 会嵌套进宿主 fs 的 ext4 调用，普通 mutex 会死锁 |

### 限制

- 同时最多 **4 个 loop 设备**（`LOOP_MAX`）；lwext4 侧
  `CONFIG_EXT4_BLOCKDEVS_COUNT` / `CONFIG_EXT4_MOUNTPOINTS_COUNT` 也是 4。
- 每个 loop 挂载会占一份 bcache（64 × 4KB = 256KB），而 lwext4 堆固定
  1MB —— rootfs + 1~2 个 loop 挂载是安全范围，别同时挂太多。
- 挂载点路径长度受 `CONFIG_EXT4_MAX_MP_NAME`（32，含结尾 `/`）限制；
  lwext4 内部要求 mountpoint 带尾斜杠，`mount.c` 会自动补。
- 文件系统类型只接受 `ext4/ext2/ext3`；`mount(2)` 只支持 `MS_RDONLY`
  （`MS_SILENT`/`MS_MGC_VAL` 兼容忽略，其余 `EINVAL`）。
- 镜像文件必须是普通文件、≥ 4KB，大小按 512 向下取整。
- `umount2` 不支持 `MNT_FORCE/MNT_DETACH`，且只检查**当前任务**是否还
  打开着挂载点下的文件（别的进程持有的 fd 不扫）。
- 卸载后镜像可能带脏 journal/superblock 计数（没有 unmount 路径的
  老问题），宿主 `e2fsck -fy` 即可；本次测试的镜像 e2fsck 两次都是 0。

### busybox 侧

busybox 的 `mount` 默认会先尝试通过 `/dev/loop-control` 建 loop 设备
（本内核没有这些节点，会报 "can't setup loop device"）。所以
`tools/gen_busybox_config.py` 强制关掉：

```
# CONFIG_FEATURE_MOUNT_LOOP is not set
# CONFIG_FEATURE_MOUNT_LOOP_CREATE is not set
```

关掉后 busybox 把镜像文件路径原样传给 `mount(2)`，由内核的 loop 层处理。

---

## 测试镜像制作（Host 侧）

```bash
# 创建 8MB ext4 镜像
dd if=/dev/zero of=disk.img bs=1M count=8
mkfs.ext4 -b 1024 disk.img

# 挂载并放入测试文件
sudo mount -o loop disk.img /mnt/test
echo "hello" | sudo tee /mnt/test/hello.txt
sudo umount /mnt/test

# 将镜像嵌入内核二进制（objcopy 方式）
aarch64-linux-musl-objcopy -I binary -O elf64-littleaarch64 \
    -B aarch64 disk.img build/disk.o
# 链接时加入 build/disk.o，在代码中用 _binary_disk_img_start 访问
```

---

## 错误码参考

lwext4 函数成功返回 `EOK (0)`，失败返回正数 errno 值（见 `include/ext4_errno.h`）：

| 值 | 含义 |
|---|---|
| `EOK` (0) | 成功 |
| `EIO` (5) | I/O 错误 |
| `ENOMEM` (12) | 内存不足 |
| `ENOENT` (2) | 文件不存在 |
| `EEXIST` (17) | 文件已存在 |
| `ENOSPC` (28) | 磁盘空间不足 |
| `EROFS` (30) | 只读文件系统 |
