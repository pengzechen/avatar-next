/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   include/fs/vfs_mounts.h - /proc/mounts 用的轻量接口

   单独一个头是为了让 fs/pseudofs 引用它时**不必** include fs/vfs.h
   （vfs.h 会拉进 <ext4.h>，pseudofs 的编译组没有 lwext4 头路径）。
*/
#ifndef FS_VFS_MOUNTS_H
#define FS_VFS_MOUNTS_H

#include "types.h"

int vfs_list_mounts(char *buf, size_t len);

#endif /* FS_VFS_MOUNTS_H */
