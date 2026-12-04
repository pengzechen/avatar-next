/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   fd_pool.h - 全局 fd 对象池声明

   类型, 池数组与池/任务级 fd 操作函数声明。
   实现位于 kernel/linux/fd_pool.c。
*/
#ifndef KERNEL_SYSCALL_FD_POOL_H
#define KERNEL_SYSCALL_FD_POOL_H

#include "types.h"
#include "fs/vfs.h"
#include "linux/io/epoll.h"
#include "driver/fd_ops.h"

/* 前向声明 task_t, 避免本头文件强制拉入 task/task.h */
struct task;
typedef struct task task_t;

/*
   全局 fd 对象池。

   128 时 `ld` 链接 uWSGI（约 150 个输入 .o）会报
   "No file descriptors available"：per-process 的 TASK_MAX_FD 是 256，
   但全局池只有 128，链接器同时打开的输入文件就把它耗尽了。512 给
   单进程上限和并发的编译/链接进程都留出余量。
*/
#define FD_POOL_SIZE 512

typedef enum {
    FDT_FREE = 0,
    FDT_ALLOCATED,
    FDT_VFS,
    FDT_ION,
    FDT_EPOLL,
    /* dma-buf：一个 fd 就是一个缓冲区句柄, ioctl/mmap 都打在它自身上。
       追加在末尾 —— 这些值是内存里的枚举, 不与任何持久化格式绑定。
    */
    FDT_DMABUF,
} fd_type_t;

typedef struct {
    fd_type_t type;
    int flags;
    char path[512];
    vfs_file_t *vfs_file;
    /* 可选服务 fd（ION / dma-buf）的操作表与私有数据。NULL = 普通 fd。 */
    const fd_ops_t *ops;
    void *priv;
    union {
        struct {
            uint32_t handle;
        } ion;
        struct {
            int16_t ep_idx;
        } epoll;
        struct {
            /* dma_buf 表的下标, 不是指针 —— 表项在 put 时会清零,
               存指针容易变成悬垂；存下标每次经 dma_buf_from_index 校验。
            */
            uint32_t idx;
        } dmabuf;
    };
    fd_waitqueue_t wq;
} fd_obj_t;

extern fd_obj_t g_fd_pool[FD_POOL_SIZE];

/* ── fd 池槽位分配 / 释放 ─────────────────────────────────────── */
int fd_pool_alloc(void);
/*
   池的实际容量。给遍历 g_fd_pool 的代码用。

   不要直接用 FD_POOL_SIZE 遍历：这个头改过之后，如果构建没有 clean，
   fd_pool.c（定义 g_fd_pool[]）可能还是旧尺寸，而别的 .o 已经按新
   尺寸循环 —— 越界读到 BSS 里的 0xffff... 就是 #PF
   （vfs_file_matches_socket+0x7 那次崩溃）。走这个函数至少保证循环
   边界和数组定义来自同一个 .o。
*/
int fd_pool_capacity(void);
void fd_pool_free(int idx);
int fd_obj_ref(int idx);
void fd_obj_close(int idx);
void fd_obj_attach_vfs(int idx, vfs_file_t *file);

/* ── 任务级 fd 表操作 ─────────────────────────────────────────── */
int task_alloc_ion_fd(task_t *task, uint32_t handle, const fd_ops_t *ops, void *priv);
int task_get_ion_handle(task_t *task, int fd, uint32_t *handle);
/* dma-buf fd：与 ion 同构, 但存的是 dma_buf 表下标 */
int task_alloc_dmabuf_fd(task_t *task, uint32_t idx, const fd_ops_t *ops, void *priv);
int task_get_dmabuf_idx(task_t *task, int fd, uint32_t *idx);
int task_alloc_fd(task_t *task, int pool_idx);
int task_take_fd(task_t *task, int fd);
fd_obj_t *task_get_fd(task_t *task, int fd);
void fd_table_inherit(task_t *child, task_t *parent);

static inline vfs_file_t *fd_obj_file(fd_obj_t *obj)
{
    return obj ? obj->vfs_file : NULL;
}

#endif /* KERNEL_SYSCALL_FD_POOL_H */
