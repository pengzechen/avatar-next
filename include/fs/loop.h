/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   include/fs/loop.h - 文件后端 loop 块设备

   把一个普通文件（例如 /test.img）包装成 lwext4 的 ext4_blockdev，
   供 mount(2) 动态挂载 ext4 镜像使用。数据面直接走 VFS 的
   pread/pwrite，不整体拷贝镜像到内存，因此镜像大小不受内核堆限制。

   限制：同一时间最多 LOOP_MAX 个 loop 设备；块大小 512 字节；
   镜像文件大小按 512 向下取整。
*/
#ifndef FS_LOOP_H
#define FS_LOOP_H

#include "types.h"

struct ext4_blockdev;

/* 打开 img_path，返回可注册给 lwext4 的块设备；失败返回 NULL。
   dev_name 会填成 "loopN"（lwext4 的设备名，不是 /dev 节点）。 */
struct ext4_blockdev *loop_attach(const char *img_path, bool read_only, char *dev_name, size_t name_len);

/* 关闭底层文件并释放 loop 槽位。必须在 ext4_umount 之后调用。 */
void loop_detach(struct ext4_blockdev *bdev);

const char *loop_bdev_name(struct ext4_blockdev *bdev);

#endif /* FS_LOOP_H */
