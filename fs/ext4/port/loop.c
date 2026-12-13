/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   fs/ext4/port/loop.c - 文件后端 loop 块设备（mount test.img 用）

   背景：lwext4 需要一个 struct ext4_blockdev 才能挂载。之前只有 virtio-blk /
   ramblk 这类开机就存在的设备，用户没法挂载一个普通文件。这里把镜像文件
   包成块设备：bread/bwrite 直接 vfs_pread/vfs_pwrite 到该文件。

   为什么可行（嵌套 I/O 不会死锁）：
     对 loop 文件系统的 ext4 调用持有 fs 全局锁；它的 bread/bwrite 又通过
     VFS 读写宿主 fs 上的镜像文件，也就是再次进入 ext4。fs/ext4/port/fs_lock.c
     的睡眠路径按 owner 任务做了可重入（depth），同一任务的嵌套调用直接放行。
     lwext4 本身是单线程库；嵌套时外层在 loop fs、内层在宿主 fs，是两套
     ext4_fs/bcache/journal，块缓存的 rbtree 不会交叉。

   限制：
     - 最多 LOOP_MAX 个；
     - 物理块 512 字节（与 virtio/ramblk 一致），镜像大小按 512 向下取整；
     - bwrite 在 read_only 时返回 EROFS。
*/

#include "types.h"
#include "string.h"
#include "klog.h"
#include "fs/vfs.h"
#include "fs/loop.h"

#include <ext4_blockdev.h>
#include <ext4_errno.h>

#define LOOP_MAX 4
#define LOOP_SECTOR 512

struct loop_dev {
    bool used;
    bool read_only;
    vfs_file_t *file;
    uint64_t size;
    char name[16];
    struct ext4_blockdev_iface iface;
    struct ext4_blockdev bdev;
    uint8_t pbuf[LOOP_SECTOR];
};

static struct loop_dev g_loops[LOOP_MAX];

static int loop_open(struct ext4_blockdev *bdev)
{
    (void)bdev;
    return EOK;
}

static int loop_close(struct ext4_blockdev *bdev)
{
    (void)bdev;
    return EOK;
}

static int loop_bread(struct ext4_blockdev *bdev, void *buf, uint64_t blk_id, uint32_t blk_cnt)
{
    struct loop_dev *lo = (struct loop_dev *)bdev->bdif->p_user;
    uint64_t off = blk_id * LOOP_SECTOR;
    size_t len = (size_t)blk_cnt * LOOP_SECTOR;

    if (!lo || !lo->used || !lo->file)
        return EIO;
    if (off + len > lo->size)
        return EIO;

    int r = vfs_pread(lo->file, buf, len, (int64_t)off);
    if (r != (int)len)
        KLOG_ERROR("[loop] bread FAIL blk=%llu cnt=%u r=%d\n", (unsigned long long)blk_id, blk_cnt, r);
    return r == (int)len ? EOK : EIO;
}

static int loop_bwrite(struct ext4_blockdev *bdev, const void *buf, uint64_t blk_id, uint32_t blk_cnt)
{
    struct loop_dev *lo = (struct loop_dev *)bdev->bdif->p_user;
    uint64_t off = blk_id * LOOP_SECTOR;
    size_t len = (size_t)blk_cnt * LOOP_SECTOR;

    if (!lo || !lo->used || !lo->file)
        return EIO;
    if (lo->read_only)
        return EROFS;
    if (off + len > lo->size)
        return EIO;

    int r = vfs_pwrite(lo->file, buf, len, (int64_t)off);
    return r == (int)len ? EOK : EIO;
}

struct ext4_blockdev *loop_attach(const char *img_path, bool read_only, char *dev_name, size_t name_len)
{
    if (!img_path || !dev_name || name_len < 6)
        return NULL;

    struct loop_dev *lo = NULL;
    for (int i = 0; i < LOOP_MAX; i++) {
        if (!g_loops[i].used) {
            lo = &g_loops[i];
            break;
        }
    }
    if (!lo)
        return NULL;

    vfs_file_t *file = NULL;
    int rc = vfs_open(img_path, read_only ? 0 /* O_RDONLY */ : 2 /* O_RDWR */, 0, &file);
    if (rc < 0 || !file)
        return NULL;

    struct kernel_stat st;
    rc = vfs_stat_file(file, &st);
    if (rc < 0 || st.st_size < 4096 || (st.st_mode & 0170000) != 0100000) {
        vfs_close(file);
        return NULL;
    }

    uint64_t size = ((uint64_t)st.st_size / LOOP_SECTOR) * LOOP_SECTOR;
    if (size < 4096) {
        vfs_close(file);
        return NULL;
    }

    memset(lo, 0, sizeof(*lo));
    lo->used = true;
    lo->read_only = read_only;
    lo->file = file;
    lo->size = size;
    for (int i = 0; i < LOOP_MAX; i++) {
        if (&g_loops[i] == lo) {
            lo->name[0] = 'l';
            lo->name[1] = 'o';
            lo->name[2] = 'o';
            lo->name[3] = 'p';
            lo->name[4] = (char)('0' + i);
            lo->name[5] = '\0';
            break;
        }
    }
    if (name_len > 6)
        name_len = 6;
    memcpy(dev_name, lo->name, name_len - 1);
    dev_name[name_len - 1] = '\0';

    lo->iface.open = loop_open;
    lo->iface.bread = loop_bread;
    lo->iface.bwrite = loop_bwrite;
    lo->iface.close = loop_close;
    lo->iface.ph_bsize = LOOP_SECTOR;
    lo->iface.ph_bcnt = size / LOOP_SECTOR;
    lo->iface.ph_bbuf = lo->pbuf;
    lo->iface.p_user = lo;

    lo->bdev.bdif = &lo->iface;
    lo->bdev.part_offset = 0;
    lo->bdev.part_size = size;

    KLOG_INFO("[loop] attached %s: %s size=%lluKB (%s)\n", lo->name, img_path, (unsigned long long)(size >> 10),
              read_only ? "ro" : "rw");
    return &lo->bdev;
}

void loop_detach(struct ext4_blockdev *bdev)
{
    if (!bdev)
        return;
    for (int i = 0; i < LOOP_MAX; i++) {
        struct loop_dev *lo = &g_loops[i];
        if (&lo->bdev != bdev)
            continue;
        if (lo->file) {
            vfs_close(lo->file);
            lo->file = NULL;
        }
        KLOG_INFO("[loop] detached %s\n", lo->name);
        memset(lo, 0, sizeof(*lo));
        return;
    }
}

const char *loop_bdev_name(struct ext4_blockdev *bdev)
{
    if (!bdev)
        return "";
    for (int i = 0; i < LOOP_MAX; i++) {
        if (&g_loops[i].bdev == bdev)
            return g_loops[i].name;
    }
    return "";
}
