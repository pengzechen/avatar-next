/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

#ifndef KERNEL_SYSCALL_FS_PIPE_H
#define KERNEL_SYSCALL_FS_PIPE_H

#include "types.h"
#include "list.h"
#include "spinlock.h"

struct task;

#define PIPE_BUF_SIZE 4096
#define PIPE_MAX      16

typedef struct {
    uint8_t buf[PIPE_BUF_SIZE];
    uint32_t rd;
    uint32_t wr;
    uint32_t count;
    int rd_refcount;
    int wr_refcount;
    int rd_pool_idx;
    int wr_pool_idx;
    struct task *blocked_reader;
    struct task *blocked_writer;
    bool fifo_node; /* named FIFO 的节点自身引用（1/1），不是真实的 open 端 */
    /*
       SMP 下 read/write 是两个任务并发改 rd/wr/count；没有锁时会出现
       丢更新/重复读。实测 `dd if=big bs=64k | cat > out` 会多出字节。
    */
    spinlock_t lock;
} pipe_t;

int pipe_alloc(struct task *task, int fds_out[2]);
/*
   named FIFO 用：只占一个 pipe_t 槽位，不分配 fd。返回的 pipe_idx 初始
   带 1/1 的“FIFO 节点自身”引用；每个 open 再 ref 它实际使用的那一端，
   unlink 且最后一个 open 关闭后由 pipe_fifo_release() 放掉节点引用。
*/
int pipe_fifo_alloc(void);
void pipe_fifo_release(int pipe_idx);
/*
   nonblock 来自调用方持有的 vfs_file_t->flags & O_NONBLOCK(F_SETFL 设的)。
   早先这两个接口没有这个参数, 管道无条件阻塞 —— 于是 fcntl(F_SETFL,
   O_NONBLOCK) 虽然把标志存进了 file->flags, 读的时候却没人看, 等着 EAGAIN
   的用户程序就永久卡死(LTP kill02 实测：它在四个管道上设了 O_NDELAY,
   然后去读"不该收到信号"的那两个, 期望拿到 EAGAIN, 结果挂在那里)。
*/
int pipe_read_endpoint(int pipe_idx, void *buf, size_t count, bool nonblock);
int pipe_write_endpoint(int pipe_idx, const void *buf, size_t count, bool nonblock);
void pipe_ref_endpoint(int pipe_idx, bool is_write_end);
void pipe_close_endpoint(int pipe_idx, bool is_write_end);
bool pipe_poll_readable_endpoint(int pipe_idx);
bool pipe_poll_writable_endpoint(int pipe_idx);

#endif /* KERNEL_SYSCALL_FS_PIPE_H */
