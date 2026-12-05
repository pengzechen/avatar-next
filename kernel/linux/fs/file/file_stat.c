/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   fs/file_stat.c - fstat / newfstatat / readlinkat / faccessat / getdents64

   由 kernel/linux/syscall.c 拆出。
*/
#include "linux/syscall_internal.h"
#include "linux/fs/fd/fd_pool.h"
#include "linux/fs/path/path.h"
#include "linux/fs/char/pty.h" /* pty_match_pts_path(漏了会退化成隐式声明) */
#include "task/task.h"
#include "fs/kernel_stat.h"
#include "string.h"
#include "klog.h"
#include "fs/vfs.h"
#include <ext4.h>
#include <ext4_errno.h>

static bool trace_heavy_task(task_t *current)
{
    return current && current->is_user_process && current->mm->heap_end >= 0x3000000ULL;
}

/* 填好内核态 stat 后再一次性回写用户。绝不能把用户指针交给
   vfs_stat_file/ext4_stat_file 直接写：用户传个未映射地址就是内核态 #PF，
   异常处理会停机（和 waitid/ioctl 那几处是同一类问题）。
*/
static void stat_copy_out(const struct kernel_stat *kst, struct kernel_stat *ust, uint64_t regs[6])
{
    if (copy_to_user_bytes(kst, ust, sizeof(*kst)) < 0)
        regs[0] = (uint64_t)(int64_t)-EFAULT;
    else
        regs[0] = 0;
}

void fstat_handler(uint64_t regs[6], task_t *current)
{
    int fd = (int)regs[0];
    struct kernel_stat *st = (struct kernel_stat *)regs[1];
    if (!st) {
        regs[0] = (uint64_t)(int64_t)-EFAULT;
        return;
    }

    fd_obj_t *obj = task_get_fd(current, fd);
    if (trace_heavy_task(current)) {
        /* (int)：kind 是无符号枚举, 两臂不统一时 ?: 的结果会被推成无符号,
           -1 这个"没有"哨兵于是触发 -Wsign-compare。
        */
        KLOG_SYSCALL("[vfsstat] pid=%u fstat fd=%d st=0x%llx path=%s kind=%d\n", current->id, fd, (uint64_t)st,
                     (obj && fd_obj_file(obj)) ? fd_obj_file(obj)->path : "<none>",
                     (obj && fd_obj_file(obj)) ? (int)fd_obj_file(obj)->kind : -1);
    }
    struct kernel_stat kst;
    /*
       fd 0/1/2 只有在「仍是隐式控制台」时才是字符设备。被显式 close
       后又被 open/dup 复用的 fd（例如 LTP fcntl01 关掉 fd 0 再 open
       目录拿回 0）必须走真实 vfs_file；否则 fstat 会错误返回 char
       device，fdopendir 报 ENOTDIR。
    */
    bool console_fd = false;
    if (obj) {
        if (!fd_obj_file(obj))
            console_fd = true; /* dup 出来的控制台对象 */
    } else if (fd >= 0 && fd <= 2) {
        console_fd = !(current->files->fd_console_closed & (uint8_t)(1U << fd));
    }
    if (console_fd) {
        memset(&kst, 0, sizeof(kst));
        kst.st_mode = 0020666; /* character device */
        kst.st_rdev = (5 << 8) | (fd == 0 ? 0 : 1);
        stat_copy_out(&kst, st, regs);
        return;
    }
    if (!obj) {
        regs[0] = (uint64_t)(int64_t)-EBADF;
        return;
    }
    /*
       pipe 的 fd 有 vfs_file（kind=VFS_FILE_PIPE），但 pipe_ops 没有 stat
       回调；直接走 vfs_stat_file 会返回 EBADF。Python 的 io.open(fd) 在
       subprocess 创建 PIPE 后会先 fstat 这个 fd，于是 pip 的 build
       isolation 在启动子进程前就失败：
           OSError: [Errno 9] Bad file descriptor
       这里按 FIFO 返回一个合法的 stat。
    */
    if (fd_obj_file(obj)->kind == VFS_FILE_PIPE || fd_obj_file(obj)->kind == VFS_FILE_FIFO) {
        memset(&kst, 0, sizeof(kst));
        kst.st_mode = 0010666; /* S_IFIFO | 0666 */
        kst.st_nlink = 1;
        kst.st_blksize = 4096;
        stat_copy_out(&kst, st, regs);
        return;
    }
    int rc = vfs_stat_file(fd_obj_file(obj), &kst);
    if (rc < 0) {
        regs[0] = (uint64_t)(int64_t)rc;
        return;
    }
    stat_copy_out(&kst, st, regs);
}

void newfstatat_handler(uint64_t regs[6], task_t *current)
{
    int dirfd = (int)regs[0];
    const char *pathname = (const char *)regs[1];
    struct kernel_stat *st = (struct kernel_stat *)regs[2];
    if (!st) {
        regs[0] = (uint64_t)(int64_t)-EFAULT;
        return;
    }
    if (!pathname || pathname[0] == '\0') {
        fd_obj_t *obj = task_get_fd(current, dirfd);
        if (trace_heavy_task(current)) {
            KLOG_SYSCALL("[vfsstat] pid=%u newfstatat empty dirfd=%d st=0x%llx path=%s kind=%d\n", current->id, dirfd,
                         (uint64_t)st, (obj && fd_obj_file(obj)) ? fd_obj_file(obj)->path : "<none>",
                         (obj && fd_obj_file(obj)) ? (int)fd_obj_file(obj)->kind : -1);
        }
        if (!obj) {
            regs[0] = (uint64_t)(int64_t)-EBADF;
            return;
        }
        struct kernel_stat kst;
        int rc = vfs_stat_file(fd_obj_file(obj), &kst);
        if (rc < 0) {
            regs[0] = (uint64_t)(int64_t)rc;
            return;
        }
        stat_copy_out(&kst, st, regs);
        return;
    }
    char abspath[512];
    int rpa = resolve_path_at(current, dirfd, pathname, abspath, sizeof(abspath));
    if (rpa < 0) {
        if (trace_heavy_task(current)) {
            KLOG_SYSCALL("[vfsstat] pid=%u newfstatat path=%s st=0x%llx rc=%d\n", current->id, pathname, (uint64_t)st,
                         rpa);
        }
        regs[0] = (uint64_t)(int64_t)rpa;
        return;
    }
    /* AT_SYMLINK_NOFOLLOW = 0x100 */
    if (!(regs[3] & 0x100))
        follow_symlinks(abspath, sizeof(abspath));
    if (trace_heavy_task(current)) {
        KLOG_SYSCALL("[vfsstat] pid=%u newfstatat path=%s resolved=%s st=0x%llx flags=0x%llx\n", current->id, pathname,
                     abspath, (uint64_t)st, regs[3]);
    }

    struct kernel_stat kst;
    if (vfs_stat_path(abspath, &kst) == 0) {
        stat_copy_out(&kst, st, regs);
        return;
    }
    int pts_idx = pty_match_pts_path(abspath);
    if (pts_idx >= 0) {
        memset(&kst, 0, sizeof(kst));
        kst.st_dev = 5;
        kst.st_ino = 256U + (uint32_t)pts_idx;
        kst.st_mode = 0020620;
        kst.st_nlink = 1;
        kst.st_rdev = ((uint64_t)136 << 8) | (uint32_t)pts_idx;
        kst.st_blksize = 4096;
        stat_copy_out(&kst, st, regs);
        return;
    }
    if (strcmp(abspath, "/dev/ptmx") == 0) {
        memset(&kst, 0, sizeof(kst));
        kst.st_dev = 5;
        kst.st_ino = 128U;
        kst.st_mode = 0020620;
        kst.st_nlink = 1;
        kst.st_rdev = ((uint64_t)5 << 8) | 2;
        kst.st_blksize = 4096;
        stat_copy_out(&kst, st, regs);
        return;
    }
    /* vfs_stat_path 已按挂载点分发（ext4/pseudofs/FAT）；不能再回退到 ext4，
       否则 FAT 路径会被错误地拿去查 ext4 根 */
    regs[0] = (uint64_t)(int64_t)-ENOENT;
}

static int proc_self_fd_readlink(task_t *current, int fdnum, char *buf, size_t bufsz)
{
    fd_obj_t *obj = task_get_fd(current, fdnum);
    if (!obj)
        return -ENOENT;

    return vfs_proc_fd_target(fd_obj_file(obj), buf, bufsz);
}

void readlinkat_handler(uint64_t regs[6], task_t *current)
{
    int dirfd = (int)regs[0];
    const char *pathname = (const char *)regs[1];
    char *lbuf = (char *)regs[2]; /* 用户指针 */
    uint64_t lbufsz = regs[3];
    if (!pathname || !lbuf) {
        regs[0] = (uint64_t)(int64_t)-EFAULT;
        return;
    }
    char abspath[512];
    /*
       必须接返回值：resolve_path_at() 在 dirfd 非法时返回 -EBADF 且根本不写
       abspath**, 忽略它就等于拿未初始化的栈去 vfs_find_mount()。
       (本文件其它几处都写了 `int rpa = ...`, 只有这里漏了。)
    */
    int rpa = resolve_path_at(current, dirfd, pathname, abspath, sizeof(abspath));
    if (rpa < 0) {
        regs[0] = (uint64_t)(int64_t)rpa;
        return;
    }
    if (trace_heavy_task(current)) {
        KLOG_SYSCALL("[vfsstat] pid=%u readlinkat path=%s resolved=%s buf=0x%llx size=0x%llx\n", current->id, pathname,
                     abspath, (uint64_t)lbuf, lbufsz);
    }

    /*
       链目标先读进内核缓冲, 最后一次性拷回用户态。

       原先直接把 lbuf(用户指针)交给 vfs_readlink → pseudo_readlink /
       ext4_readlink, 由它们 memcpy 进去。用户传个非法地址就是内核态写坏
       地址 → 内核缺页 → handle_exception 的 platform_shutdown() → 整机挂死。
       这是 CLAUDE.md 里那条规则的又一个漏网处。
    */
    char klbuf[256];
    size_t want = ((size_t)lbufsz < sizeof(klbuf)) ? (size_t)lbufsz : sizeof(klbuf);
    if (want == 0) {
        regs[0] = (uint64_t)(int64_t)-EINVAL;
        return;
    }

    int rc;

    /* /proc/self/fd/N — resolve from task fd table */
    if (strncmp(abspath, "/proc/self/fd/", 14) == 0) {
        const char *p = abspath + 14;
        int fdnum = 0;
        while (*p >= '0' && *p <= '9')
            fdnum = fdnum * 10 + (*p++ - '0');
        if (*p == '\0') {
            rc = proc_self_fd_readlink(current, fdnum, klbuf, want);
            goto copy_out;
        }
    }

    rc = vfs_readlink(abspath, klbuf, want);

copy_out:
    if (rc < 0) {
        regs[0] = (uint64_t)(int64_t)rc;
        return;
    }
    /*
       copy_to_user_bytes() 内部用 user_range_ok() 校验；地址非法时返回负值
       而不是让内核去踩它。返回 EFAULT 是 readlink(2) 的正确语义。
    */
    if (copy_to_user_bytes(klbuf, lbuf, (uint64_t)rc) < 0) {
        regs[0] = (uint64_t)(int64_t)-EFAULT;
        return;
    }
    regs[0] = (uint64_t)rc;
}

void faccessat_handler(uint64_t regs[6], task_t *current)
{
    int dirfd = (int)regs[0];
    const char *pathname = (const char *)regs[1];
    (void)regs[2]; /* mode */
    (void)regs[3]; /* flags */

    if (!pathname) {
        regs[0] = (uint64_t)(int64_t)-EFAULT;
        return;
    }

    char abspath[512];
    int rpa = resolve_path_at(current, dirfd, pathname, abspath, sizeof(abspath));
    if (rpa < 0) {
        regs[0] = (uint64_t)(int64_t)rpa;
        return;
    }
    follow_symlinks(abspath, sizeof(abspath));

    struct kernel_stat _tmpst;
    if (vfs_stat_path(abspath, &_tmpst) == 0) {
        regs[0] = 0;
        return;
    }

    /* 不再回退到 ext4_inode_exist：FAT 路径必须走上面的 VFS 分发 */
    regs[0] = (uint64_t)(int64_t)-ENOENT;
}

void getdents64_handler(uint64_t regs[6], task_t *current)
{
    int fd = (int)regs[0];
    char *buf = (char *)regs[1];
    uint64_t count = regs[2];
    if (!buf || count < 32) {
        regs[0] = (uint64_t)(int64_t)-EINVAL;
        return;
    }

    fd_obj_t *obj = task_get_fd(current, fd);
    if (!obj) {
        regs[0] = (uint64_t)(int64_t)-ENOTDIR;
        return;
    }

    if (fd_obj_file(obj)) {
        int rc = vfs_getdents(fd_obj_file(obj), buf, (size_t)count);
        regs[0] = rc >= 0 ? (uint64_t)rc : (uint64_t)(int64_t)rc;
        return;
    }
    regs[0] = (uint64_t)(int64_t)-ENOTDIR;
}
