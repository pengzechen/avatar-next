/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   fs/file_io.c - read / write / writev / lseek / sendfile / fsync / fdatasync

   由 kernel/linux/syscall.c 拆出。
*/
#include "linux/syscall.h"
#include "linux/syscall_internal.h"
#include "linux/fs/fd/fd_pool.h"
#include "linux/fs/char/tty.h"
#include "task/task.h"
#include "task/sched.h"
#include "klog.h"
#include "fs/vfs.h"

#define IOV_MAX_AVATAR 1024
#define IOV_BATCH      16 /* 每次从用户态拷到内核栈的 iovec 项数 */
#define USER_PTR_LIMIT 0x80000000ULL

/* write_handler 往内核搬用户数据的块大小。取小值是为了直接在栈上开,
   不为此引入一次 kmalloc/free(write 是最高频的 syscall 之一)。
   内核栈 16 KB, 2 KB 的局部数组在 syscall 调用链深度下是安全的。
*/
#define WRITE_USER_CHUNK 2048

/* 本地这份曾经只查范围, 现在统一走 linux/fs/path/path.c 的 user_range_accessible：
   范围 + 每页映射。理由见那里的注释(writev02 用"合法但已 munmap"的地址
   让 copy_*_bytes 里的裸拷贝踩空 → 内核态 #PF → 停机)。
*/

static bool trace_heavy_task(task_t *current)
{
    return current && current->is_user_process && current->mm->heap_end >= 0x3000000ULL;
}

/*
   pread/pwrite 的 fd 语义（Linux）：
     - 目录：pread → EISDIR，pwrite → EBADF
     - pipe/pty/socket 等非普通文件 → ESPIPE
     - 普通文件但访问模式不匹配（pread 用 O_WRONLY / pwrite 用 O_RDONLY）
       → EBADF
*/
#define ACCMODE_MASK_AVATAR 3
#define ACC_WRONLY_AVATAR   1

static int prw_fd_check(fd_obj_t *obj, bool is_write)
{
    if (!obj || !fd_obj_file(obj))
        return -EBADF;

    vfs_file_t *f = fd_obj_file(obj);
    if (vfs_file_is_dir(f))
        return is_write ? -EBADF : -EISDIR;
    if (!vfs_file_is_regular(f))
        return -ESPIPE;

    int acc = f->flags & ACCMODE_MASK_AVATAR;
    if (is_write ? (acc == 0) : (acc == ACC_WRONLY_AVATAR))
        return -EBADF;
    return 0;
}

/*
   copy_iov_batch - 从用户 iovec 数组拷一批(最多 IOV_BATCH 项)到内核栈

   IOV_BATCH 只是**内核栈数组的大小**, 不是 ABI 上限。Linux 的 IOV_MAX 是
   1024, 调用方可以一次给这么多项；以前这里把 iovcnt > IOV_COPY_MAX(16)
   直接判成 EINVAL, 结果是：

     dropbear 的 write_packet() 用 writev(sock, iov, iov_count), iov_count
     最多 50（packet.c 的 `struct iovec iov[50]`）。SSH 发送队列积压超过
     16 个包时（pty 输出快、TCP 发送窗口又恰好满），writev 就 EINVAL；
     dropbear 对 EINVAL 的处置是 dropbear_exit("Error writing: ...") ——
     现象就是"ssh 里跑到一半 Connection closed by remote host"，而内核
     一切正常、进程还活着。

   正确做法：按 Linux 语义放行到 IOV_MAX_AVATAR, 每次只拷一批、处理完再
   拷下一批。返回本批项数, 失败返回负 errno。
*/
static int copy_iov_batch(struct kernel_iovec *dst, const struct kernel_iovec *uiov, int iovcnt, int start)
{
    int n = iovcnt - start;

    if (n > IOV_BATCH)
        n = IOV_BATCH;
    if (n <= 0)
        return 0;

    if (copy_from_user_bytes((const void *)(uiov + start), dst, (size_t)n * sizeof(*dst)) < 0)
        return -EFAULT;

    for (int i = 0; i < n; i++) {
        if (dst[i].iov_len > (1ULL << 31))
            return -EINVAL;
        if (dst[i].iov_len != 0 && !user_range_accessible((const void *)(uintptr_t)dst[i].iov_base, dst[i].iov_len))
            return -EFAULT;
    }
    return n;
}

void read_handler(uint64_t regs[6], task_t *current)
{
    int fd = (int)regs[0];
    char *buf = (char *)regs[1];
    uint64_t count = regs[2];
    if (count == 0) {
        regs[0] = 0;
        return;
    }
    if (!buf) {
        regs[0] = (uint64_t)(int64_t)-EFAULT;
        return;
    }

    fd_obj_t *obj = task_get_fd(current, fd);
    if (obj && fd_obj_file(obj)) {
        /*
           read 侧和 write 侧是同一个洞：vfs_read 会直接往用户缓冲里写
           (ext4_fread → memcpy), 未映射的地址就是内核态 #PF → 停机。
           write 侧现在把数据先搬进内核缓冲；read 侧方向相反, 代价最小的做法
           是先验"这一段每一页都映射着"。校验通过后当前页表就是该进程的
           用户页表(syscall 期间 CR3 未切走), 直接写是安全的。
        */
        if (!user_range_accessible(buf, count)) {
            regs[0] = (uint64_t)(int64_t)-EFAULT;
            return;
        }
        if (trace_heavy_task(current)) {
            KLOG_SYSCALL("[vfsio] pid=%u read fd=%d path=%s buf=0x%llx count=0x%llx off=0x%llx\n", current->id, fd,
                         fd_obj_file(obj)->path, (uint64_t)buf, count, fd_obj_file(obj)->offset);
        }
        int rc = vfs_read(fd_obj_file(obj), buf, (size_t)count);
        if (trace_heavy_task(current)) {
            KLOG_SYSCALL("[vfsio] pid=%u read fd=%d rc=%d new_off=0x%llx\n", current->id, fd, rc,
                         fd_obj_file(obj)->offset);
        }
        regs[0] = rc >= 0 ? (uint64_t)rc : (uint64_t)(int64_t)rc;
        return;
    }

    /*
       fd 0 的「隐式控制台」只在没被 close 过时成立。ash 后台任务会
       close(0) 再 open("/dev/null")；如果这里继续把已关闭的 0 当控制台，
       read(0) 会读串口而不是 EBADF。
    */
    bool console_read = false;
    if (fd == 0)
        console_read = !(current->files->fd_console_closed & 0x1U);
    else if (obj && !fd_obj_file(obj))
        console_read = true;

    if (console_read) {
        /* stdin 未重定向：通过 UART 环形缓冲区读取 */
        int raw = !(g_termios.c_lflag & 0x0002u);  /* !ICANON */
        int do_cr = (g_termios.c_iflag & 0x0100u); /* ICRNL */
        uint64_t n = 0;
        int eintr = 0;
        while (n < count) {
            signal_check_uart();
            if (current->pending_sigs & ~current->blocked_sigs) {
                eintr = 1;
                break;
            }
            char c;
            if (uart_ringbuf_pop(&c)) {
                if (do_cr && c == '\r')
                    c = '\n';
                buf[n++] = c;
                if (raw)
                    break;
                if (c == '\n')
                    break;
            } else {
                task_yield();
            }
        }
        regs[0] = eintr ? (uint64_t)(int64_t)-EINTR : n;
    } else {
        regs[0] = (uint64_t)(int64_t)-EBADF;
    }
}

void pread64_handler(uint64_t regs[6], task_t *current)
{
    int fd = (int)regs[0];
    char *buf = (char *)regs[1];
    uint64_t count = regs[2];
    int64_t offset = (int64_t)regs[3];

    if (count == 0) {
        regs[0] = 0;
        return;
    }
    if (!buf) {
        regs[0] = (uint64_t)(int64_t)-EFAULT;
        return;
    }
    if (offset < 0) {
        regs[0] = (uint64_t)(int64_t)-EINVAL;
        return;
    }

    fd_obj_t *obj = task_get_fd(current, fd);
    int ferr = prw_fd_check(obj, false);
    if (ferr < 0) {
        regs[0] = (uint64_t)(int64_t)ferr;
        return;
    }
    if (!user_range_accessible(buf, count)) {
        regs[0] = (uint64_t)(int64_t)-EFAULT;
        return;
    }

    if (trace_heavy_task(current)) {
        KLOG_SYSCALL("[vfsio] pid=%u pread fd=%d path=%s buf=0x%llx count=0x%llx off=0x%llx\n", current->id, fd,
                     fd_obj_file(obj)->path, (uint64_t)buf, count, (uint64_t)offset);
    }
    int rc = vfs_pread(fd_obj_file(obj), buf, (size_t)count, offset);
    if (trace_heavy_task(current)) {
        KLOG_SYSCALL("[vfsio] pid=%u pread fd=%d rc=%d\n", current->id, fd, rc);
    }
    regs[0] = rc >= 0 ? (uint64_t)rc : (uint64_t)(int64_t)rc;
}

void write_handler(uint64_t regs[6], task_t *current)
{
    int fd = (int)regs[0];
    const char *buf = (const char *)regs[1];
    uint64_t count = regs[2];
    if (count == 0) {
        regs[0] = 0;
        return;
    }
    if (!buf) {
        regs[0] = (uint64_t)(int64_t)-EFAULT;
        return;
    }

    fd_obj_t *wobj = task_get_fd(current, fd);
    if (wobj && fd_obj_file(wobj)) {
        /*
           注意： 用户缓冲必须先落进内核, 再把内核地址交给 VFS/ext4/块设备。

           这里以前是把 buf(用户指针)裸传给 vfs_write, 于是一路穿到
           ramblk_bwrite 的 `memcpy(dst, buf, n)` —— 用户给个不在页表里的
           地址就是内核态 #PF → platform_panic → 整机停机。

           LTP writev02 正是冲着这个来的, 它的 iovec 第一项就是
           `{(caddr_t)-1, 8192}`：期望内核返回 EFAULT, 而不是崩。
           实测崩溃现场：CR2=0x50002000, U=0,
             #0 ramblk_bwrite #2 ext4_fwrite #5 write_handler #6 writev_handler

           用分块而不是一次 kmalloc 整块：count 是用户给的, 可以大到离谱,
           先分配再校验等于让用户决定内核分配多少；分块则天然有界, 第一块
           拷不动就直接 EFAULT(copy_from_user_bytes 内部走 user_range_ok)。
           与 Linux 的"部分写"语义也一致：已经写成功的字节数照常返回。
        */
        char kbuf[WRITE_USER_CHUNK];
        uint64_t done = 0;

        while (done < count) {
            size_t n = (size_t)(count - done);
            if (n > sizeof(kbuf))
                n = sizeof(kbuf);

            if (copy_from_user_bytes(buf + done, kbuf, n) < 0) {
                /* 一个字节都没写成 → EFAULT；已写成的部分按部分写返回 */
                regs[0] = done ? done : (uint64_t)(int64_t)-EFAULT;
                return;
            }

            int rc = vfs_write(fd_obj_file(wobj), kbuf, n);
            if (rc < 0) {
                regs[0] = done ? done : (uint64_t)(int64_t)rc;
                return;
            }
            done += (uint64_t)rc;
            if ((size_t)rc < n)
                break; /* 后端短写, 别硬凑 */
        }

        regs[0] = done;
        return;
    }

    bool console_write = false;
    if (fd == 1 || fd == 2)
        console_write = !(current->files->fd_console_closed & (uint8_t)(1U << fd));
    else if (wobj && !fd_obj_file(wobj))
        console_write = true;

    if (console_write) {
        regs[0] = sys_write(buf, count);
    } else {
        regs[0] = (uint64_t)(int64_t)-EBADF;
    }
}

void pwrite64_handler(uint64_t regs[6], task_t *current)
{
    int fd = (int)regs[0];
    const char *buf = (const char *)regs[1];
    uint64_t count = regs[2];
    int64_t offset = (int64_t)regs[3];

    if (count == 0) {
        regs[0] = 0;
        return;
    }
    if (!buf) {
        regs[0] = (uint64_t)(int64_t)-EFAULT;
        return;
    }
    if (offset < 0) {
        regs[0] = (uint64_t)(int64_t)-EINVAL;
        return;
    }

    fd_obj_t *obj = task_get_fd(current, fd);
    int ferr = prw_fd_check(obj, true);
    if (ferr < 0) {
        regs[0] = (uint64_t)(int64_t)ferr;
        return;
    }

    /*
       和 write_handler 同样的理由：用户缓冲必须先拷到内核，不能把用户指针
       一路交给 ext4_fwrite。分块上限由栈上的 kbuf 决定。
    */
    char kbuf[WRITE_USER_CHUNK];
    uint64_t done = 0;
    while (done < count) {
        size_t n = (size_t)(count - done);
        if (n > sizeof(kbuf))
            n = sizeof(kbuf);
        if (done > (uint64_t)(INT64_MAX - offset)) {
            regs[0] = done ? done : (uint64_t)(int64_t)-EINVAL;
            return;
        }
        if (copy_from_user_bytes(buf + done, kbuf, n) < 0) {
            regs[0] = done ? done : (uint64_t)(int64_t)-EFAULT;
            return;
        }
        int rc = vfs_pwrite(fd_obj_file(obj), kbuf, n, offset + (int64_t)done);
        if (rc < 0) {
            regs[0] = done ? done : (uint64_t)(int64_t)rc;
            return;
        }
        done += (uint64_t)rc;
        if ((size_t)rc < n)
            break;
    }
    regs[0] = done;
}

void readv_handler(uint64_t regs[6], task_t *current)
{
    int fd = (int)regs[0];
    struct kernel_iovec *uiov = (struct kernel_iovec *)regs[1];
    int iovcnt = (int)regs[2];

    if (iovcnt == 0) {
        regs[0] = 0;
        return;
    }
    if (iovcnt < 0 || iovcnt > IOV_MAX_AVATAR || !uiov) {
        regs[0] = (uint64_t)(int64_t)-EINVAL;
        return;
    }

    uint64_t total = 0;
    for (int base = 0; base < iovcnt; base += IOV_BATCH) {
        struct kernel_iovec iov[IOV_BATCH];
        int n = copy_iov_batch(iov, uiov, iovcnt, base);

        if (n < 0) {
            regs[0] = total ? total : (uint64_t)(int64_t)n;
            return;
        }

        for (int i = 0; i < n; i++) {
            uint64_t iov_base = iov[i].iov_base;
            uint64_t len = iov[i].iov_len;
            if (len == 0)
                continue;
            if (iov_base == 0) {
                regs[0] = total ? total : (uint64_t)(int64_t)-EFAULT;
                return;
            }

            uint64_t rregs[6] = { 0 };
            rregs[0] = (uint64_t)fd;
            rregs[1] = iov_base;
            rregs[2] = len;
            read_handler(rregs, current);

            int64_t ret = (int64_t)rregs[0];
            if (ret < 0) {
                regs[0] = total ? total : (uint64_t)ret;
                return;
            }
            total += (uint64_t)ret;
            if ((uint64_t)ret < len) {
                regs[0] = total;
                return; /* 短读：后面的 iovec 不再处理 */
            }
        }
    }
    regs[0] = total;
}

void writev_handler(uint64_t regs[6], task_t *current)
{
    int fd = (int)regs[0];
    struct kernel_iovec *uiov = (struct kernel_iovec *)regs[1];
    int iovcnt = (int)regs[2];

    if (iovcnt == 0) {
        regs[0] = 0;
        return;
    }
    if (iovcnt < 0 || iovcnt > IOV_MAX_AVATAR || !uiov) {
        regs[0] = (uint64_t)(int64_t)-EINVAL;
        return;
    }

    fd_obj_t *wv_obj = task_get_fd(current, fd);
    if (!wv_obj && fd != 0 && fd != 1 && fd != 2) {
        regs[0] = (uint64_t)(int64_t)-EBADF;
        return;
    }
    uint64_t total = 0;
    for (int base = 0; base < iovcnt; base += IOV_BATCH) {
        struct kernel_iovec iov[IOV_BATCH];
        int n = copy_iov_batch(iov, uiov, iovcnt, base);

        if (n < 0) {
            regs[0] = total ? total : (uint64_t)(int64_t)n;
            return;
        }

        for (int i = 0; i < n; i++) {
            if (!iov[i].iov_base || iov[i].iov_len == 0)
                continue;
            uint64_t wregs[6] = { (uint64_t)fd, iov[i].iov_base, iov[i].iov_len, 0, 0, 0 };
            write_handler(wregs, current);
            int64_t ret = (int64_t)wregs[0];
            if (ret < 0) {
                regs[0] = total ? total : (uint64_t)ret;
                return;
            }
            total += (uint64_t)ret;
            if ((uint64_t)ret < iov[i].iov_len) {
                regs[0] = total;
                return; /* 短写：后面的 iovec 不再处理 */
            }
        }
    }
    regs[0] = total;
}

void lseek_handler(uint64_t regs[6], task_t *current)
{
    int fd = (int)regs[0];
    int64_t offset = (int64_t)regs[1];
    int whence = (int)regs[2];
    fd_obj_t *obj = task_get_fd(current, fd);
    if (!obj) {
        regs[0] = (uint64_t)(int64_t)-EBADF;
        return;
    }
    if (fd_obj_file(obj)) {
        uint64_t new_off = 0;
        int rc = vfs_seek(fd_obj_file(obj), offset, whence, &new_off);
        regs[0] = rc == 0 ? new_off : (uint64_t)(int64_t)rc;
    } else {
        regs[0] = (uint64_t)(int64_t)-EBADF;
    }
}

void sendfile_handler(uint64_t regs[6], task_t *current)
{
    int out_fd = (int)regs[0];
    int in_fd = (int)regs[1];
    uint64_t uoff = regs[2];
    size_t count = (size_t)regs[3];

    fd_obj_t *in_obj = task_get_fd(current, in_fd);
    vfs_file_t *in_file = in_obj ? fd_obj_file(in_obj) : NULL;

    /*
       Linux sendfile 的 in_fd 必须是"支持 mmap 的普通文件"；pipe/socket/控制台
       不是。返回 EINVAL 而不是 0 很关键：
         - busybox 的 bb_copyfd_eof() 第一次尝试 sendfile，拿到 EINVAL 才会
           回退到 read/write；
         - 以前这里对非文件 in_fd 返回 0（"EOF"），cat 便以为读完了 ——
           `echo hi | cat` / `$(cat file)` 全部静默丢数据。
    */
    if (!in_file || !vfs_file_is_regular(in_file)) {
        regs[0] = (uint64_t)(int64_t)-EINVAL;
        return;
    }

    fd_obj_t *out_obj = task_get_fd(current, out_fd);
    vfs_file_t *out_file = out_obj ? fd_obj_file(out_obj) : NULL;
    if (out_fd >= 0 && out_fd <= 2) {
        /* 0/1/2 可能被 dup2 到 pipe/pty/file；没有对象才是隐式控制台 */
    } else if (!out_file) {
        regs[0] = (uint64_t)(int64_t)-EBADF;
        return;
    }

    uint64_t off = 0;
    bool have_off = (uoff != 0);
    if (have_off && copy_from_user_bytes((const void *)uoff, &off, sizeof(off)) < 0) {
        regs[0] = (uint64_t)(int64_t)-EFAULT;
        return;
    }

    char sbuf[1024];
    size_t total = 0;
    while (total < count) {
        size_t want = count - total;
        if (want > sizeof(sbuf))
            want = sizeof(sbuf);

        int nr;
        if (have_off)
            nr = vfs_pread(in_file, sbuf, want, (int64_t)off);
        else
            nr = vfs_read(in_file, sbuf, want);
        if (nr <= 0)
            break;

        if (out_file) {
            int wr = vfs_write(out_file, sbuf, (size_t)nr);
            if (wr < 0) {
                if (total == 0)
                    total = (size_t)(int64_t)wr;
                break;
            }
            total += (size_t)wr;
            if (wr < nr)
                break;
        } else {
            /* 隐式控制台：klog_write 是写物理 UART 的唯一入口(整段持锁) */
            klog_write(sbuf, (size_t)nr);
            total += (size_t)nr;
        }

        if (have_off)
            off += (uint64_t)nr;
    }

    if (have_off && copy_to_user_bytes(&off, (void *)uoff, sizeof(off)) < 0) {
        regs[0] = (uint64_t)(int64_t)-EFAULT;
        return;
    }

    regs[0] = (uint64_t)total;
}
