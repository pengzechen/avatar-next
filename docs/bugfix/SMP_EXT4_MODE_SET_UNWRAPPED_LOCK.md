# SMP：`ext4_mode_set` 漏在 `--wrap` 清单外，bcache 的 LRU 红黑树被写坏

**日期**: 2026-12-03
**影响架构**: aarch64（实际命中）；riscv64 / x86_64 同一份 VFS 代码，SMP>1 同样有风险
**严重性**: 高（启动过程中整机异常；`ext4_buf_lru_RB_REMOVE_COLOR` 解引用野指针）
**触发条件**: 多核启动 rootfs，一个任务在 `open(..., O_CREAT)` 新建文件，
另一个核同时在 `exec` 并 `ext4_fread` 读大文件（`/busybox`、dropbear 等）

---

## 一、症状

aarch64、`SMP=8`、`run-fs` 启动，日志在加载 `/busybox` 的同时出现
dropbear 后台任务，随后 CPU4 在 EL1 数据异常：

```
[INFO][C1] kernel/main.c:77: [busybox_loader] Loading /busybox from filesystem...
[13] Jan 01 00:00:00 Running in background
[ERROR][C4] boot/aarch64/exception.c:31: [el1_sync] exception
[ERROR][C4] boot/aarch64/exception.c:33: [el1_sync] EC=0x25, ESR=0x96000007, FAR=0x707 (translation=1 perm=0)
=== BACKTRACE (fault) [C4 'dropbearmulti' id=13] ===
  #0  0xffff0000400de8b0  ext4_buf_lru_RB_REMOVE_COLOR+0x70
  #1  0xffff0000400df944  ext4_bcache_alloc+0x24
  #2  0xffff0000400e0928  ext4_block_get_noread+0x64
  #3  0xffff0000400e0970  ext4_block_get+0x20
  #4  0xffff0000400e8a70  ext4_dir_dx_find_entry+0x110
  #5  0xffff0000400e7ab0  ext4_dir_find_entry+0x170
  #6  0xffff0000400e26d8  ext4_generic_open2+0x138
  #7  0xffff0000400e2a08  ext4_trans_get_inode_ref+0x34
  #8  0xffff0000400e4e80  ext4_mode_set+0x50
  #9  0xffff0000400b4e44  ext4_mount_open+0x234
  #10 0xffff000040095d68  openat_handler+0x798
```

`EC=0x25` 是 EL1 自己的数据异常；`ISS=0x7` 是 translation fault level 3，
`FAR=0x707` 说明 `RB_REMOVE_COLOR` 把一个非指针值当成了节点地址。bcache 的
LRU 红黑树结构已经损坏。

## 二、根因：`--wrap` 清单漏了 `ext4_mode_set`

lwext4 的 bcache 是**全局**的，LRU 是一棵无内部锁的红黑树。内核用
`fs/ext4/port/fs_lock.c` 的链接期 `--wrap` 把每个公开 API 调用包进同一把
可重入 fs 锁，从而在 SMP 下串行化 lwext4。`-Wl,--wrap=<sym>` 只对清单里的
符号生效；**漏掉的符号不会报错，只是那条路径完全不拿锁**。

`fs/vfs/vfs.c` 的 `ext4_mount_open()` 在 `O_CREAT` 新建文件后会调用
`ext4_mode_set()` 落盘权限位：

```c
if (created)
    ext4_mode_set(path, (uint32_t)(mode & 07777));
```

但 `ext4_mode_set` 同时漏在两份清单之外：

- `mk/vendor.mk` 的 `LWEXT4_WRAP_SYMS`（没有生成 `-Wl,--wrap=ext4_mode_set`）
- `fs/ext4/port/fs_lock.c` 的 `FS_WRAP(...)` 表

于是：

1. CPU4 上的 dropbearmulti `open(O_CREAT)` 走到 `ext4_mode_set`，**不拿 fs
   锁**，直接开始 `ext4_trans_get_inode_ref` → `ext4_block_get` →
   `ext4_bcache_alloc`；
2. 与此同时 CPU1 正在 `ext4_fread` 读 `/busybox`（这个调用在清单里，持锁），
   也在 `ext4_bcache_alloc` / LRU 树上增删节点；
3. 两边并发改同一棵红黑树，树被写坏，下一次 `RB_REMOVE_COLOR` 就踩到
   `0x707`。

这也解释了为什么 trace 的顶端恰好是 `ext4_mode_set` 这条**唯一**没被包的
路径，而不是 `ext4_fread`。

## 三、修复

1. 把 `ext4_mode_set` 同时加入 `LWEXT4_WRAP_SYMS` 和 `FS_WRAP(...)` 表。
2. 新增构建期机械检查 `tools/check_lwext4_wraps.sh`（`make ... kernel` 的
   `check-lwext4-wrap` 目标）：用 `nm` 取 lwext4 目标文件定义的全局符号，
   与第一方目标文件的未定义符号求交集，任何不在 `LWEXT4_WRAP_SYMS` 里的
   符号都让链接前失败，并打印调用它的 `.o`。漏包装从此不再可能悄悄上线。

## 四、验证

- 三个架构 `make PLATFORM=qemu-virt-{aarch64,riscv64,x86_64} kernel` 全部通过
  `check-lwext4-wrap`，`kallsyms --verify` 也通过。
- `nm build/qemu-virt-aarch64/kernel_aarch64.elf` 可见
  `__wrap_ext4_mode_set`；`ext4_mount_open` 的调用点被改道到包装函数。
- aarch64 `SMP=8` 连续启动 8 次，全部到达 `/ #`，无 `el1_sync` / backtrace；
  修复前同样的启动序列第一次就命中上面的崩溃。

## 五、教训

“链接期包装”是一个**沉默失效**的机制：清单少一个符号，编译、链接、启动
都可能正常，直到某次并发才炸。凡是靠清单枚举的同步点，都必须有机械核对
（`nm` 对符号，而不是靠 `grep` 源码），并且检查要放在链接之前。
