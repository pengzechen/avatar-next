/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   linux/io/eventfd.h — eventfd 对象池与 read/write/poll 语义

   eventfd 是一个 64 位内核计数器 + 可读可写的 fd：
     - read：取走计数（EFD_SEMAPHORE 时每次只取 1，否则全取并清零）
     - write：把用户给的 8 字节加到计数上
     - poll：计数 > 0 可读；计数 < UINT64_MAX 可写

   对象生命周期挂在 vfs_file_t 的 close 上（dup/fork 共享同一个 vfs_file，
   只有最后一个引用关闭时才 eventfd_release）。阻塞等待用每对象一个
   blocked_reader/blocked_writer 槽位，和 pipe 一样是"单等待者"模型 ——
   eventfd 的典型用法本来就是单读单写。
*/
#ifndef KERNEL_LINUX_IO_EVENTFD_H
#define KERNEL_LINUX_IO_EVENTFD_H

#include "types.h"

struct task;

#define EVENTFD_MAX 32

/* 返回对象下标（>=0）；负数是 -errno。 */
int eventfd_alloc(uint64_t initval, bool semaphore);
void eventfd_release(int idx);

/*
   nonblock 来自 vfs_file_t->flags & O_NONBLOCK（fcntl(F_SETFL) 也会改它）。
   两者返回实际读/写的字节数（8），阻塞被信号打断时返回 -EINTR。
*/
int eventfd_read(int idx, void *buf, size_t len, bool nonblock);
int eventfd_write(int idx, const void *buf, size_t len, bool nonblock);

/* 供 vfs_file_ops.poll 使用；返回 EPOLLIN/EPOLLOUT 位。 */
uint32_t eventfd_poll(int idx);

#endif /* KERNEL_LINUX_IO_EVENTFD_H */
