/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   include/fs/fs_read.h — 给内核驱动用的"读文件头"轻接口

   驱动（如 WiFi 固件加载）只需要"把文件前 N 字节读进来"，不应该为了
   这个去 include fs/vfs.h —— 那会把 lwext4 的 ext4.h 拉进驱动的编译
   单元，多出一堆 include 路径和配置宏。实现在 fs/vfs/vfs.c，ext4 的
   依赖留在 fs/ 内部。
*/

#ifndef FS_FS_READ_H
#define FS_FS_READ_H

#include "types.h"

/*
   打开 path，读取最多 cap 字节到 buf，并尽量返回文件总大小。
   返回实际读到的字节数（>0），失败返回负值。
*/
int fs_read_file_head(const char *path, void *buf, size_t cap, uint64_t *out_size);

/*
   从 path 的 offset 处读最多 len 字节到 buf。
   返回实际读到的字节数（>=0），失败返回负值。
*/
int fs_read_file_range(const char *path, uint64_t offset, void *buf, size_t len);

#endif /* FS_FS_READ_H */
