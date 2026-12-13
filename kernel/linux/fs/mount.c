/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   kernel/linux/fs/mount.c - mount(2) / umount2(2)

   之前 mount 是"假的"：busybox 的 mount 只读 /proc/mounts，内核里没有
   mount(2) 处理。这里实现真正的挂载，目前支持 ext4 镜像文件：

       mount -t ext4 /test.img /mnt/test
       umount /mnt/test

   数据面：fs/ext4/port/loop.c 把镜像文件包成 lwext4 块设备；
   VFS 动态挂载表按最长前缀路由；/proc/mounts 由挂载表实时生成。

   限制：
     - 只支持 ext4/ext2/ext3 和 MS_RDONLY；MS_REMOUNT/MS_BIND/MNT_DETACH
       等返回 EINVAL（不支持不等于假装成功）；
     - 挂载点路径长度受 CONFIG_EXT4_MAX_MP_NAME 限制（32 字节，含结尾 '/'）；
     - umount 只检查**当前任务**是否还打开着挂载点下的文件；别的进程持有
       的 fd 目前不扫（单用户场景够用，多进程并发 umount 需要再补）。
*/

#include "linux/syscall_internal.h"
#include "linux/fs/fd/fd_pool.h"
#include "linux/fs/path/path.h"
#include "task/task.h"
#include "fs/vfs.h"
#include "fs/loop.h"
#include "vfs/vfs_internal.h"
#include "klog.h"
#include "string.h"

#include <ext4.h>
#include <ext4_errno.h>

#define MOUNT_MS_RDONLY 1u
/* busybox mount 默认带 MS_SILENT；老 mount(2) 调用方还可能带 MS_MGC_VAL。
   这两个对内核无副作用，直接忽略，否则 busybox 的 mount 一律 EINVAL。 */
#define MOUNT_MS_SILENT 0x8000u
#define MOUNT_MS_MGC_VAL 0xC0ED0000u

static int copy_user_path(uint64_t uaddr, char *dst, size_t dstsz)
{
    if (!uaddr)
        return -EINVAL;
    int n = copy_string_from_user((const char *)uaddr, dst, (int)dstsz);
    if (n < 0)
        return -EFAULT;
    return 0;
}

/* 当前任务是否有 fd 指向 path 或其子路径 */
static bool mount_busy(task_t *current, const char *path)
{
    if (!current || !path)
        return false;
    size_t plen = strlen(path);
    for (uint32_t fd = 0; fd < TASK_MAX_FD; fd++) {
        fd_obj_t *obj = task_get_fd(current, (int)fd);
        vfs_file_t *file = obj ? fd_obj_file(obj) : NULL;
        if (!file || !file->path[0])
            continue;
        if (strncmp(file->path, path, plen) == 0 && (file->path[plen] == '\0' || file->path[plen] == '/'))
            return true;
    }
    return false;
}

/* 把目标路径转成 lwext4 要的带结尾 '/' 的 mountpoint */
static int make_mount_point(const char *path, char *mp, size_t mpsz)
{
    size_t len = strlen(path);
    if (len == 0 || len + 2 > mpsz)
        return -ENAMETOOLONG;
    memcpy(mp, path, len);
    mp[len] = '/';
    mp[len + 1] = '\0';
    return 0;
}

static bool mount_fs_supported(const char *fstype)
{
    return !fstype[0] || strcmp(fstype, "ext4") == 0 || strcmp(fstype, "ext3") == 0 || strcmp(fstype, "ext2") == 0;
}

void mount_handler(uint64_t regs[6], task_t *current)
{
    char fstype[32];
    char abs_source[512], abs_target[512];
    char mp[600], dev_name[16];
    struct kernel_stat st;

    if (regs[2]) {
        if (copy_user_path(regs[2], fstype, sizeof(fstype)) < 0) {
            regs[0] = (uint64_t)(int64_t)-EFAULT;
            return;
        }
    } else {
        fstype[0] = '\0';
    }

    uint64_t flags = regs[3];
    flags &= ~(uint64_t)(MOUNT_MS_SILENT | MOUNT_MS_MGC_VAL);
    if (flags & ~(uint64_t)MOUNT_MS_RDONLY) {
        /* MS_REMOUNT / MS_BIND / MS_MOVE 等暂不支持，明确失败 */
        regs[0] = (uint64_t)(int64_t)-EINVAL;
        return;
    }
    if (!mount_fs_supported(fstype)) {
        regs[0] = (uint64_t)(int64_t)-ENODEV;
        return;
    }
    bool read_only = (flags & MOUNT_MS_RDONLY) != 0;

    /*
       resolve_path_at 的参数是**用户指针**（它内部 copy_string_from_user）；
       不要把已经拷到内核的 target/source 再传进来，否则 user_range 检查
       会拒绝内核地址 → EFAULT（这个坑刚踩过）。
    */
    int rc = resolve_path_at(current, AT_FDCWD, (const char *)regs[1], abs_target, (int)sizeof(abs_target));
    if (rc < 0) {
        regs[0] = (uint64_t)(int64_t)rc;
        return;
    }
    rc = resolve_path_at(current, AT_FDCWD, (const char *)regs[0], abs_source, (int)sizeof(abs_source));
    if (rc < 0) {
        regs[0] = (uint64_t)(int64_t)rc;
        return;
    }

    /* 目标必须是目录；已挂载点交给 vfs_mount_add_ext4 的 EEXIST */
    rc = vfs_stat_path(abs_target, &st);
    if (rc < 0) {
        regs[0] = (uint64_t)(int64_t)rc;
        return;
    }
    if ((st.st_mode & 0170000) != 0040000) {
        regs[0] = (uint64_t)(int64_t)-ENOTDIR;
        return;
    }

    rc = make_mount_point(abs_target, mp, sizeof(mp));
    if (rc < 0) {
        regs[0] = (uint64_t)(int64_t)rc;
        return;
    }

    struct ext4_blockdev *bdev = loop_attach(abs_source, read_only, dev_name, sizeof(dev_name));
    if (!bdev) {
        /* 镜像不存在/不是普通文件/太小/loop 槽位满，统一 EINVAL 太含糊；
           区分不了就用 ENODEV，日志里 loop 会打细节。 */
        regs[0] = (uint64_t)(int64_t)-ENODEV;
        return;
    }

    rc = ext4_device_register(bdev, dev_name);
    if (rc != EOK) {
        loop_detach(bdev);
        regs[0] = (uint64_t)(int64_t)-EBUSY;
        return;
    }

    rc = ext4_mount(dev_name, mp, read_only);
    if (rc != EOK) {
        ext4_device_unregister(dev_name);
        loop_detach(bdev);
        regs[0] = (uint64_t)(int64_t)-rc;
        return;
    }

    rc = vfs_mount_add_ext4(abs_target, abs_source, read_only, bdev);
    if (rc < 0) {
        ext4_umount(mp);
        ext4_device_unregister(dev_name);
        loop_detach(bdev);
        regs[0] = (uint64_t)(int64_t)rc;
        return;
    }

    KLOG_INFO("[mount] %s on %s type ext4 (%s)\n", abs_source, abs_target, read_only ? "ro" : "rw");
    regs[0] = 0;
}

void umount2_handler(uint64_t regs[6], task_t *current)
{
    char abs_target[512], mp[600];

    if (regs[1] != 0) {
        /* MNT_FORCE / MNT_DETACH / MNT_EXPIRE 暂不支持 */
        regs[0] = (uint64_t)(int64_t)-EINVAL;
        return;
    }

    int rc = resolve_path_at(current, AT_FDCWD, (const char *)regs[0], abs_target, (int)sizeof(abs_target));
    if (rc < 0) {
        regs[0] = (uint64_t)(int64_t)rc;
        return;
    }
    rc = make_mount_point(abs_target, mp, sizeof(mp));
    if (rc < 0) {
        regs[0] = (uint64_t)(int64_t)rc;
        return;
    }

    struct ext4_blockdev *bdev = NULL;
    rc = vfs_mount_get_bdev(abs_target, &bdev);
    if (rc < 0 || !bdev) {
        regs[0] = (uint64_t)(int64_t)-EINVAL;
        return;
    }
    if (mount_busy(current, abs_target)) {
        regs[0] = (uint64_t)(int64_t)-EBUSY;
        return;
    }

    rc = ext4_umount(mp);
    if (rc != EOK) {
        regs[0] = (uint64_t)(int64_t)-rc;
        return;
    }

    const char *dev_name = loop_bdev_name(bdev);
    ext4_device_unregister(dev_name);
    vfs_mount_remove(abs_target);
    loop_detach(bdev);

    KLOG_INFO("[mount] %s unmounted\n", abs_target);
    regs[0] = 0;
}
