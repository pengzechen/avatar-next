/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   net/sock_syscall.c - socket syscall handlers

   Translates Linux syscall ABI (sockaddr_in, etc.) into
   kernel socket API (ksocket.h) calls.
*/
#include "linux/syscall_internal.h"
#include "linux/fs/fd/fd_pool.h"
#include "linux/net/ksocket.h"
#include "linux/netlink.h"
#include "task/task.h"
#include "klog.h"
#include "string.h"
#include "fs/vfs.h"
#include "mm/kmalloc.h"

/* Linux sockaddr_in layout */
struct kernel_sockaddr_in {
    uint16_t sin_family;
    uint16_t sin_port; /* network byte order */
    uint32_t sin_addr; /* network byte order */
    uint8_t sin_zero[8];
};

#define AF_INET       2
#define SOCK_STREAM   1
#define SOCK_DGRAM    2
#define SOCK_NONBLOCK 04000
#define SOCK_CLOEXEC  02000000
#define O_NONBLOCK    04000

static uint16_t ntohs_val(uint16_t x)
{
    return (uint16_t)((x >> 8) | (x << 8));
}

static uint16_t htons_val(uint16_t x)
{
    return (uint16_t)((x >> 8) | (x << 8));
}

void socket_handler(uint64_t regs[6], task_t *current)
{
    int domain = (int)regs[0];
    int type = (int)regs[1];
    int protocol = (int)regs[2];

    int si = ksock_create(domain, type, protocol);
    if (si < 0) {
        regs[0] = (uint64_t)(int64_t)si;
        return;
    }

    int pool = fd_pool_alloc();
    if (pool < 0) {
        ksock_close(si);
        regs[0] = (uint64_t)(int64_t)-EMFILE;
        return;
    }

    int fd_flags = (type & SOCK_NONBLOCK) ? O_NONBLOCK : 0;
    vfs_file_t *vf = NULL;
    if (vfs_create_socket_file(si, fd_flags, &vf) != 0) {
        ksock_close(si);
        fd_pool_free(pool);
        regs[0] = (uint64_t)(int64_t)-EMFILE;
        return;
    }
    fd_obj_attach_vfs(pool, vf);

    int fd = task_alloc_fd(current, pool);
    if (fd < 0) {
        vfs_close(vf);
        fd_pool_free(pool);
        regs[0] = (uint64_t)(int64_t)-EMFILE;
        return;
    }

    regs[0] = (uint64_t)fd;
}

static int get_sock_idx(task_t *current, int fd)
{
    fd_obj_t *obj = task_get_fd(current, fd);
    if (!obj)
        return -1;
    return vfs_socket_index(fd_obj_file(obj));
}

/*
   socketpair(domain, type, protocol, sv[2])

   只支持 AF_UNIX + SOCK_STREAM/SOCK_DGRAM —— 这正是 nginx 的
   ngx_channel 和 uWSGI 内部通道用的组合。两个 fd 走普通 socket fd 的
   路径（VFS_FILE_SOCKET -> ksock），所以 read/write 与
   send/recv/sendmsg/recvmsg 都自动可用。

   仍不支持 SCM_RIGHTS（sendmsg 的 msg_control 被丢弃）：nginx 的
   master/worker 模式除了 socketpair 还要用它传监听 fd，本次不在范围内。
*/
void socketpair_handler(uint64_t regs[6], task_t *current)
{
    int domain = (int)regs[0];
    int type = (int)regs[1];
    int protocol = (int)regs[2];
    void *usv = (void *)regs[3];

    if (domain != 1 /* AF_UNIX */) {
        regs[0] = (uint64_t)(int64_t)-EAFNOSUPPORT;
        return;
    }
    if (!usv) {
        regs[0] = (uint64_t)(int64_t)-EFAULT;
        return;
    }

    int si[2];
    int rc = ksock_pair(type, protocol, si);
    if (rc < 0) {
        regs[0] = (uint64_t)(int64_t)rc;
        return;
    }

    int fd_flags = (type & SOCK_NONBLOCK) ? O_NONBLOCK : 0;

    int pool0 = fd_pool_alloc();
    if (pool0 < 0) {
        ksock_close(si[0]);
        ksock_close(si[1]);
        regs[0] = (uint64_t)(int64_t)-EMFILE;
        return;
    }
    int pool1 = fd_pool_alloc();
    if (pool1 < 0) {
        fd_pool_free(pool0);
        ksock_close(si[0]);
        ksock_close(si[1]);
        regs[0] = (uint64_t)(int64_t)-EMFILE;
        return;
    }

    vfs_file_t *vf0 = NULL;
    vfs_file_t *vf1 = NULL;
    if (vfs_create_socket_file(si[0], fd_flags, &vf0) != 0 || vfs_create_socket_file(si[1], fd_flags, &vf1) != 0) {
        if (vf0)
            vfs_discard_unopened(vf0);
        if (vf1)
            vfs_discard_unopened(vf1);
        fd_pool_free(pool0);
        fd_pool_free(pool1);
        ksock_close(si[0]);
        ksock_close(si[1]);
        regs[0] = (uint64_t)(int64_t)-EMFILE;
        return;
    }
    fd_obj_attach_vfs(pool0, vf0);
    fd_obj_attach_vfs(pool1, vf1);

    int fd0 = task_alloc_fd(current, pool0);
    if (fd0 < 0) {
        vfs_close(vf0);
        vfs_close(vf1);
        fd_pool_free(pool0);
        fd_pool_free(pool1);
        regs[0] = (uint64_t)(int64_t)-EMFILE;
        return;
    }
    int fd1 = task_alloc_fd(current, pool1);
    if (fd1 < 0) {
        current->files->fd_table[fd0] = -1;
        vfs_close(vf0);
        vfs_close(vf1);
        fd_pool_free(pool0);
        fd_pool_free(pool1);
        regs[0] = (uint64_t)(int64_t)-EMFILE;
        return;
    }

    int sv[2] = { fd0, fd1 };
    if (copy_to_user_bytes(sv, usv, sizeof(sv)) < 0) {
        current->files->fd_table[fd0] = -1;
        current->files->fd_table[fd1] = -1;
        vfs_close(vf0);
        vfs_close(vf1);
        fd_pool_free(pool0);
        fd_pool_free(pool1);
        regs[0] = (uint64_t)(int64_t)-EFAULT;
        return;
    }

    if (type & SOCK_CLOEXEC) {
        current->files->fd_cloexec[fd0 / 8] |= (uint8_t)(1U << (fd0 % 8));
        current->files->fd_cloexec[fd1 / 8] |= (uint8_t)(1U << (fd1 % 8));
    }

    KLOG_SYSCALL("[ksock] socketpair: pid=%u fds=%d,%d si=%d,%d type=0x%x\n", current->id, fd0, fd1, si[0], si[1],
                 type);
    regs[0] = 0;
}

/*
   syscall 路径（sendto/recvfrom/sendmsg/recvmsg）和 read/write 不一样：
   它们不经过 vfs_file_ops，必须自己把 fd 的 O_NONBLOCK 翻译成
   KSOCK_MSG_DONTWAIT。musl 的 DNS 解析器创建的是 SOCK_NONBLOCK 的 UDP
   socket；漏掉这一步时，SERVFAIL 重发后的 recvmsg 会阻塞在 ksock 里，
   getaddrinfo() 永远不返回（python -m http.server 的 getfqdn 就卡在这）。
*/
static int sock_nonblock_flag(task_t *current, int fd)
{
    fd_obj_t *obj = task_get_fd(current, fd);
    if (!obj)
        return 0;
    vfs_file_t *vf = fd_obj_file(obj);
    if (!vf)
        return 0;
    return (vf->flags & O_NONBLOCK) ? KSOCK_MSG_DONTWAIT : 0;
}

void bind_handler(uint64_t regs[6], task_t *current)
{
    int fd = (int)regs[0];
    struct kernel_sockaddr_in *addr = (struct kernel_sockaddr_in *)regs[1];

    int si = get_sock_idx(current, fd);
    if (si < 0) {
        regs[0] = (uint64_t)(int64_t)-EBADF;
        return;
    }
    if (!addr) {
        regs[0] = (uint64_t)(int64_t)-EFAULT;
        return;
    }

    uint16_t family;
    if (copy_from_user_bytes(addr, &family, sizeof(family)) < 0) {
        regs[0] = (uint64_t)(int64_t)-EFAULT;
        return;
    }

    int rc;
    if (family == AF_NETLINK) {
        struct sockaddr_nl nl;
        if (copy_from_user_bytes(addr, &nl, sizeof(nl)) < 0) {
            regs[0] = (uint64_t)(int64_t)-EFAULT;
            return;
        }
        rc = ksock_bind(si, nl.nl_pid, 0);
    } else {
        struct kernel_sockaddr_in sa;
        if (copy_from_user_bytes(addr, &sa, sizeof(sa)) < 0) {
            regs[0] = (uint64_t)(int64_t)-EFAULT;
            return;
        }
        rc = ksock_bind(si, sa.sin_addr, ntohs_val(sa.sin_port));
    }
    regs[0] = rc < 0 ? (uint64_t)(int64_t)rc : 0;
}

void listen_handler(uint64_t regs[6], task_t *current)
{
    int fd = (int)regs[0];
    int backlog = (int)regs[1];

    int si = get_sock_idx(current, fd);
    if (si < 0) {
        regs[0] = (uint64_t)(int64_t)-EBADF;
        return;
    }

    int rc = ksock_listen(si, backlog);
    regs[0] = rc < 0 ? (uint64_t)(int64_t)rc : 0;
}

void accept_handler(uint64_t regs[6], task_t *current)
{
    int fd = (int)regs[0];
    struct kernel_sockaddr_in *addr = (struct kernel_sockaddr_in *)regs[1];
    uint32_t *addrlen = (uint32_t *)regs[2];
    int accept_flags = (int)regs[3];

    fd_obj_t *listen_obj = task_get_fd(current, fd);
    int si = listen_obj ? vfs_socket_index(fd_obj_file(listen_obj)) : -1;
    if (si < 0) {
        regs[0] = (uint64_t)(int64_t)-EBADF;
        return;
    }

    int kflags = 0;
    if ((listen_obj->flags & O_NONBLOCK) || (accept_flags & SOCK_NONBLOCK))
        kflags |= KSOCK_MSG_DONTWAIT;

    uint32_t out_addr;
    uint16_t out_port;
    int new_si = ksock_accept(si, &out_addr, &out_port, kflags);
    KLOG_SYSCALL("[sock] accept fd=%d listen_flags=0x%x accept_flags=0x%x kflags=0x%x rc=%d\n", fd, listen_obj->flags,
                 accept_flags, kflags, new_si);
    if (new_si < 0) {
        regs[0] = (uint64_t)(int64_t)new_si;
        return;
    }

    int pool = fd_pool_alloc();
    if (pool < 0) {
        ksock_close(new_si);
        regs[0] = (uint64_t)(int64_t)-EMFILE;
        return;
    }

    int fd_flags = 0;
    if ((listen_obj->flags & O_NONBLOCK) || (accept_flags & SOCK_NONBLOCK))
        fd_flags |= O_NONBLOCK;
    vfs_file_t *vf = NULL;
    if (vfs_create_socket_file(new_si, fd_flags, &vf) != 0) {
        ksock_close(new_si);
        fd_pool_free(pool);
        regs[0] = (uint64_t)(int64_t)-EMFILE;
        return;
    }
    fd_obj_attach_vfs(pool, vf);

    int new_fd = task_alloc_fd(current, pool);
    if (new_fd < 0) {
        vfs_close(vf);
        fd_pool_free(pool);
        regs[0] = (uint64_t)(int64_t)-EMFILE;
        return;
    }

    if (addr) {
        memset(addr, 0, sizeof(*addr));
        addr->sin_family = AF_INET;
        addr->sin_port = htons_val(out_port);
        addr->sin_addr = out_addr;
    }
    if (addrlen)
        *addrlen = sizeof(struct kernel_sockaddr_in);

    regs[0] = (uint64_t)new_fd;
}

void connect_handler(uint64_t regs[6], task_t *current)
{
    int fd = (int)regs[0];
    struct kernel_sockaddr_in *addr = (struct kernel_sockaddr_in *)regs[1];

    int si = get_sock_idx(current, fd);
    if (si < 0) {
        regs[0] = (uint64_t)(int64_t)-EBADF;
        return;
    }
    if (!addr) {
        regs[0] = (uint64_t)(int64_t)-EFAULT;
        return;
    }

    int rc = ksock_connect(si, addr->sin_addr, ntohs_val(addr->sin_port));
    regs[0] = rc < 0 ? (uint64_t)(int64_t)rc : 0;
}

void sendto_handler(uint64_t regs[6], task_t *current)
{
    int fd = (int)regs[0];
    const void *buf = (const void *)regs[1];
    size_t len = (size_t)regs[2];
    int flags = (int)regs[3];
    struct kernel_sockaddr_in *dest = (struct kernel_sockaddr_in *)regs[4];

    int si = get_sock_idx(current, fd);
    if (si < 0) {
        regs[0] = (uint64_t)(int64_t)-EBADF;
        return;
    }
    flags |= sock_nonblock_flag(current, fd);

    int rc;
    if (dest) {
        rc = ksock_sendto(si, buf, len, flags, dest->sin_addr, ntohs_val(dest->sin_port));
    } else {
        rc = ksock_send(si, buf, len, flags);
    }
    regs[0] = rc < 0 ? (uint64_t)(int64_t)rc : (uint64_t)rc;
}

void recvfrom_handler(uint64_t regs[6], task_t *current)
{
    int fd = (int)regs[0];
    void *buf = (void *)regs[1];
    size_t len = (size_t)regs[2];
    int flags = (int)regs[3];
    struct kernel_sockaddr_in *src = (struct kernel_sockaddr_in *)regs[4];
    uint32_t *addrlen = (uint32_t *)regs[5];

    int si = get_sock_idx(current, fd);
    if (si < 0) {
        regs[0] = (uint64_t)(int64_t)-EBADF;
        return;
    }
    flags |= sock_nonblock_flag(current, fd);

    int rc;
    bool is_nl = ksock_is_netlink(si);
    if (src) {
        uint32_t out_addr;
        uint16_t out_port;
        rc = ksock_recvfrom(si, buf, len, flags, &out_addr, &out_port);
        if (rc >= 0) {
            if (is_nl) {
                struct sockaddr_nl nl;
                memset(&nl, 0, sizeof(nl));
                nl.nl_family = AF_NETLINK;
                if (copy_to_user_bytes(&nl, src, sizeof(nl)) < 0) {
                    regs[0] = (uint64_t)(int64_t)-EFAULT;
                    return;
                }
                uint32_t alen = sizeof(nl);
                if (addrlen && copy_to_user_bytes(&alen, addrlen, sizeof(alen)) < 0) {
                    regs[0] = (uint64_t)(int64_t)-EFAULT;
                    return;
                }
            } else {
                struct kernel_sockaddr_in sa;
                memset(&sa, 0, sizeof(sa));
                sa.sin_family = AF_INET;
                sa.sin_port = htons_val(out_port);
                sa.sin_addr = out_addr;
                if (copy_to_user_bytes(&sa, src, sizeof(sa)) < 0) {
                    regs[0] = (uint64_t)(int64_t)-EFAULT;
                    return;
                }
                uint32_t alen = sizeof(sa);
                if (addrlen && copy_to_user_bytes(&alen, addrlen, sizeof(alen)) < 0) {
                    regs[0] = (uint64_t)(int64_t)-EFAULT;
                    return;
                }
            }
        }
    } else {
        rc = ksock_recv(si, buf, len, flags);
    }
    regs[0] = rc < 0 ? (uint64_t)(int64_t)rc : (uint64_t)rc;
}

void setsockopt_handler(uint64_t regs[6], task_t *current)
{
    int fd = (int)regs[0];
    int level = (int)regs[1];
    int optname = (int)regs[2];
    const void *v = (const void *)regs[3];
    uint32_t len = (uint32_t)regs[4];

    int si = get_sock_idx(current, fd);
    if (si < 0) {
        regs[0] = (uint64_t)(int64_t)-EBADF;
        return;
    }

    /* optval 是用户指针：先校验并拷进内核，ksock 里不再碰用户地址 */
    uint8_t kbuf[64];
    if (v && len > 0) {
        if (len > sizeof(kbuf)) {
            regs[0] = (uint64_t)(int64_t)-EINVAL;
            return;
        }
        if (copy_from_user_bytes(v, kbuf, len) < 0) {
            regs[0] = (uint64_t)(int64_t)-EFAULT;
            return;
        }
        v = kbuf;
    }

    int rc = ksock_setsockopt(si, level, optname, v, len);
    regs[0] = rc < 0 ? (uint64_t)(int64_t)rc : 0;
}

void getsockopt_handler(uint64_t regs[6], task_t *current)
{
    int fd = (int)regs[0];
    int level = (int)regs[1];
    int optname = (int)regs[2];
    void *v = (void *)regs[3];
    uint32_t *len = (uint32_t *)regs[4];

    int si = get_sock_idx(current, fd);
    if (si < 0) {
        regs[0] = (uint64_t)(int64_t)-EBADF;
        return;
    }

    uint32_t klen = 0;
    if (len && copy_from_user_bytes(len, &klen, sizeof(klen)) < 0) {
        regs[0] = (uint64_t)(int64_t)-EFAULT;
        return;
    }
    if (klen > 64)
        klen = 64;

    uint8_t kbuf[64];
    memset(kbuf, 0, sizeof(kbuf));
    int rc = ksock_getsockopt(si, level, optname, kbuf, &klen);
    if (rc < 0) {
        regs[0] = (uint64_t)(int64_t)rc;
        return;
    }
    if (v && len && klen > 0) {
        uint32_t n = klen > sizeof(kbuf) ? (uint32_t)sizeof(kbuf) : klen;
        if (copy_to_user_bytes(kbuf, v, n) < 0 || copy_to_user_bytes(&klen, len, sizeof(klen)) < 0) {
            regs[0] = (uint64_t)(int64_t)-EFAULT;
            return;
        }
    }
    regs[0] = 0;
}

void getsockname_handler(uint64_t regs[6], task_t *current)
{
    int fd = (int)regs[0];
    struct kernel_sockaddr_in *addr = (struct kernel_sockaddr_in *)regs[1];
    uint32_t *addrlen = (uint32_t *)regs[2];

    int si = get_sock_idx(current, fd);
    if (si < 0) {
        regs[0] = (uint64_t)(int64_t)-EBADF;
        return;
    }

    if (ksock_is_netlink(si)) {
        struct sockaddr_nl nl;
        memset(&nl, 0, sizeof(nl));
        nl.nl_family = AF_NETLINK;
        nl.nl_pid = ksock_netlink_pid(si);
        if (addr && copy_to_user_bytes(&nl, addr, sizeof(nl)) < 0) {
            regs[0] = (uint64_t)(int64_t)-EFAULT;
            return;
        }
        uint32_t alen = sizeof(nl);
        if (addrlen && copy_to_user_bytes(&alen, addrlen, sizeof(alen)) < 0) {
            regs[0] = (uint64_t)(int64_t)-EFAULT;
            return;
        }
        regs[0] = 0;
        return;
    }

    uint32_t a;
    uint16_t p;
    int rc = ksock_getsockname(si, &a, &p);
    if (rc < 0) {
        regs[0] = (uint64_t)(int64_t)rc;
        return;
    }

    struct kernel_sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons_val(p);
    sa.sin_addr = a;
    if (addr && copy_to_user_bytes(&sa, addr, sizeof(sa)) < 0) {
        regs[0] = (uint64_t)(int64_t)-EFAULT;
        return;
    }
    uint32_t alen = sizeof(sa);
    if (addrlen && copy_to_user_bytes(&alen, addrlen, sizeof(alen)) < 0) {
        regs[0] = (uint64_t)(int64_t)-EFAULT;
        return;
    }
    regs[0] = 0;
}

void getpeername_handler(uint64_t regs[6], task_t *current)
{
    int fd = (int)regs[0];
    struct kernel_sockaddr_in *addr = (struct kernel_sockaddr_in *)regs[1];
    uint32_t *addrlen = (uint32_t *)regs[2];

    int si = get_sock_idx(current, fd);
    if (si < 0) {
        regs[0] = (uint64_t)(int64_t)-EBADF;
        return;
    }

    if (ksock_is_netlink(si)) {
        struct sockaddr_nl nl;
        memset(&nl, 0, sizeof(nl));
        nl.nl_family = AF_NETLINK;
        if (addr && copy_to_user_bytes(&nl, addr, sizeof(nl)) < 0) {
            regs[0] = (uint64_t)(int64_t)-EFAULT;
            return;
        }
        uint32_t alen = sizeof(nl);
        if (addrlen && copy_to_user_bytes(&alen, addrlen, sizeof(alen)) < 0) {
            regs[0] = (uint64_t)(int64_t)-EFAULT;
            return;
        }
        regs[0] = 0;
        return;
    }

    uint32_t a;
    uint16_t p;
    int rc = ksock_getpeername(si, &a, &p);
    if (rc < 0) {
        regs[0] = (uint64_t)(int64_t)rc;
        return;
    }

    struct kernel_sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons_val(p);
    sa.sin_addr = a;
    if (addr && copy_to_user_bytes(&sa, addr, sizeof(sa)) < 0) {
        regs[0] = (uint64_t)(int64_t)-EFAULT;
        return;
    }
    uint32_t alen = sizeof(sa);
    if (addrlen && copy_to_user_bytes(&alen, addrlen, sizeof(alen)) < 0) {
        regs[0] = (uint64_t)(int64_t)-EFAULT;
        return;
    }
    regs[0] = 0;
}

void shutdown_handler(uint64_t regs[6], task_t *current)
{
    int fd = (int)regs[0];
    int how = (int)regs[1];

    int si = get_sock_idx(current, fd);
    if (si < 0) {
        regs[0] = (uint64_t)(int64_t)-EBADF;
        return;
    }

    int rc = ksock_shutdown(si, how);
    regs[0] = rc < 0 ? (uint64_t)(int64_t)rc : 0;
}

/* ── sendmsg / recvmsg ─────────────────────────────────────────
   musl 的 DNS 解析（getaddrinfo）走 sendto + poll + recvmsg；内核之前
   把 sendmsg/recvmsg 一律 ENOSYS，所以 /etc/hosts 之外的域名都解析失败。
   这里把 iovec 聚合成/散开成一整块内核缓冲，再复用 sendto/recvfrom 路径。
*/
#define SOCK_IOV_MAX 16
#define SOCK_MSG_MAX (256U * 1024U)

static int copy_iov_array(struct kernel_iovec *dst, uint64_t uiov, uint64_t iovcnt)
{
    if (iovcnt > SOCK_IOV_MAX)
        return -EINVAL;
    for (uint64_t i = 0; i < iovcnt; i++) {
        const void *u = (const void *)(uintptr_t)(uiov + i * sizeof(struct kernel_iovec));
        if (copy_from_user_bytes(u, &dst[i], sizeof(dst[i])) < 0)
            return -EFAULT;
        if (dst[i].iov_len > (1ULL << 31))
            return -EINVAL;
    }
    return 0;
}

void sendmsg_handler(uint64_t regs[6], task_t *current)
{
    int fd = (int)regs[0];
    int flags = (int)regs[2];
    struct kernel_msghdr mh;

    if (copy_from_user_bytes((const void *)regs[1], &mh, sizeof(mh)) < 0) {
        regs[0] = (uint64_t)(int64_t)-EFAULT;
        return;
    }

    struct kernel_iovec iov[SOCK_IOV_MAX];
    int rc = copy_iov_array(iov, mh.msg_iov, mh.msg_iovlen);
    if (rc < 0) {
        regs[0] = (uint64_t)(int64_t)rc;
        return;
    }

    uint64_t total = 0;
    for (uint64_t i = 0; i < mh.msg_iovlen; i++) {
        total += iov[i].iov_len;
        if (total > SOCK_MSG_MAX) {
            regs[0] = (uint64_t)(int64_t)-EINVAL;
            return;
        }
    }

    uint8_t *kbuf = kmalloc((size_t)(total ? total : 1));
    if (!kbuf) {
        regs[0] = (uint64_t)(int64_t)-ENOMEM;
        return;
    }

    uint64_t off = 0;
    for (uint64_t i = 0; i < mh.msg_iovlen; i++) {
        if (iov[i].iov_len == 0)
            continue;
        if (copy_from_user_bytes((const void *)(uintptr_t)iov[i].iov_base, kbuf + off, iov[i].iov_len) < 0) {
            kfree(kbuf);
            regs[0] = (uint64_t)(int64_t)-EFAULT;
            return;
        }
        off += iov[i].iov_len;
    }

    int si = get_sock_idx(current, fd);
    if (si < 0) {
        kfree(kbuf);
        regs[0] = (uint64_t)(int64_t)-EBADF;
        return;
    }
    flags |= sock_nonblock_flag(current, fd);

    if (mh.msg_name && mh.msg_namelen >= sizeof(struct kernel_sockaddr_in)) {
        struct kernel_sockaddr_in dest;
        if (copy_from_user_bytes((const void *)mh.msg_name, &dest, sizeof(dest)) < 0) {
            kfree(kbuf);
            regs[0] = (uint64_t)(int64_t)-EFAULT;
            return;
        }
        rc = ksock_sendto(si, kbuf, total, flags, dest.sin_addr, ntohs_val(dest.sin_port));
    } else {
        rc = ksock_send(si, kbuf, total, flags);
    }

    kfree(kbuf);
    regs[0] = rc < 0 ? (uint64_t)(int64_t)rc : (uint64_t)rc;
}

void recvmsg_handler(uint64_t regs[6], task_t *current)
{
    int fd = (int)regs[0];
    int flags = (int)regs[2];
    struct kernel_msghdr mh;

    if (copy_from_user_bytes((const void *)regs[1], &mh, sizeof(mh)) < 0) {
        regs[0] = (uint64_t)(int64_t)-EFAULT;
        return;
    }

    struct kernel_iovec iov[SOCK_IOV_MAX];
    int rc = copy_iov_array(iov, mh.msg_iov, mh.msg_iovlen);
    if (rc < 0) {
        regs[0] = (uint64_t)(int64_t)rc;
        return;
    }

    uint64_t total = 0;
    for (uint64_t i = 0; i < mh.msg_iovlen; i++) {
        total += iov[i].iov_len;
        if (total > SOCK_MSG_MAX) {
            regs[0] = (uint64_t)(int64_t)-EINVAL;
            return;
        }
    }

    uint8_t *kbuf = kmalloc((size_t)(total ? total : 1));
    if (!kbuf) {
        regs[0] = (uint64_t)(int64_t)-ENOMEM;
        return;
    }

    int si = get_sock_idx(current, fd);
    if (si < 0) {
        kfree(kbuf);
        regs[0] = (uint64_t)(int64_t)-EBADF;
        return;
    }
    flags |= sock_nonblock_flag(current, fd);

    uint32_t src = 0;
    uint16_t sport = 0;
    rc = ksock_recvfrom(si, kbuf, total, flags, &src, &sport);
    if (rc < 0) {
        kfree(kbuf);
        regs[0] = (uint64_t)(int64_t)rc;
        return;
    }

    uint64_t off = 0;
    uint32_t left = (uint32_t)rc;
    for (uint64_t i = 0; i < mh.msg_iovlen && left > 0; i++) {
        uint64_t n = iov[i].iov_len < left ? iov[i].iov_len : left;
        if (n == 0)
            continue;
        if (copy_to_user_bytes(kbuf + off, (void *)(uintptr_t)iov[i].iov_base, n) < 0) {
            kfree(kbuf);
            regs[0] = (uint64_t)(int64_t)-EFAULT;
            return;
        }
        off += n;
        left -= (uint32_t)n;
    }

    if (ksock_is_netlink(si)) {
        struct sockaddr_nl nl;
        memset(&nl, 0, sizeof(nl));
        nl.nl_family = AF_NETLINK;
        if (mh.msg_name && mh.msg_namelen >= sizeof(nl)) {
            if (copy_to_user_bytes(&nl, (void *)mh.msg_name, sizeof(nl)) < 0) {
                kfree(kbuf);
                regs[0] = (uint64_t)(int64_t)-EFAULT;
                return;
            }
        }
        mh.msg_namelen = sizeof(nl);
    } else if (mh.msg_name && mh.msg_namelen >= sizeof(struct kernel_sockaddr_in) && (src || sport)) {
        struct kernel_sockaddr_in sa;
        memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_port = htons_val(sport);
        sa.sin_addr = src;
        if (copy_to_user_bytes(&sa, (void *)mh.msg_name, sizeof(sa)) < 0) {
            kfree(kbuf);
            regs[0] = (uint64_t)(int64_t)-EFAULT;
            return;
        }
        mh.msg_namelen = sizeof(sa);
    } else {
        mh.msg_namelen = 0;
    }
    mh.msg_flags = 0;
    mh.msg_controllen = 0;
    if (copy_to_user_bytes(&mh, (void *)regs[1], sizeof(mh)) < 0) {
        kfree(kbuf);
        regs[0] = (uint64_t)(int64_t)-EFAULT;
        return;
    }

    kfree(kbuf);
    regs[0] = (uint64_t)rc;
}
