/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   include/driver/blk_cache.h — 块设备数据 cache（4 KiB 粒度）

   背景：lwext4 的 ext4_bcache 只服务元数据/间接块，文件数据走
   ext4_block_readbytes() -> bdif->bread 直读块设备，不经过缓存。
   结果 python/g++ 每次启动都把 libpython/libstdc++/stdlib 从 SD 重读一遍。

   这一层放在块设备接口下面：按 512B LBA 接收，按 4 KiB 块缓存，
   对 lwext4、ELF loader、file-backed mmap 全部透明。写路径只做失效
   （write-through），不缓存脏数据，避免掉电语义变化。

   只缓存 4 KiB 对齐、4 KiB 整数倍的读；零散小读直接下发。
*/

#ifndef DRIVER_BLK_CACHE_H
#define DRIVER_BLK_CACHE_H

#include "types.h"

/* 初始化（幂等）；在块设备 probe 里调用一次。 */
void blk_cache_init(void);

/*
   blk_cache_read - 尝试整段命中缓存
   @lba512: 起始 512B LBA（必须 8 扇区对齐）
   @buf:    目标
   @sectors: 扇区数（必须 8 的整数倍）
   返回 true 表示全部命中并已拷贝；false 表示未命中（buf 内容未定义）。
*/
bool blk_cache_read(uint64_t lba512, void *buf, uint32_t sectors);

/* 把一段已从设备读到的数据填入缓存（同样要求 4 KiB 对齐/整数倍）。 */
void blk_cache_fill(uint64_t lba512, const void *buf, uint32_t sectors);

/* 写路径失效：覆盖到的 4 KiB 块全部丢弃（允许非对齐/非整数倍）。 */
void blk_cache_invalidate(uint64_t lba512, uint32_t sectors);

#endif /* DRIVER_BLK_CACHE_H */
