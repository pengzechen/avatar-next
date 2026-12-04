/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

#ifndef KERNEL_SYSCALL_NET_KSOCKET_H
#define KERNEL_SYSCALL_NET_KSOCKET_H

#include "types.h"

struct task;

/* 每个 socket fd 占一个槽位（socketpair 一次占两个）。KSOCK_MAX 原来
   只有 32，nginx/uWSGI 这类"监听 + 若干连接 + 内部通道"的进程很容易
   撞上限；64 与 FD_POOL_SIZE=128 之间留出余量，静态数组只多占几十 KB。 */
#define KSOCK_MAX          64
#define KSOCK_BACKLOG_MAX  32
#define KSOCK_RECV_QMAX    64
#define KSOCK_MSG_DONTWAIT 0x40

/*
   socketpair 的每个端各有一条接收环形缓冲。64 KiB 对 nginx 的
   ngx_channel（几十字节的控制消息）和 uWSGI 的 master/worker 通道
   都绰绰有余；两条加起来 128 KiB，KSOCK_MAX=64 时最坏约 4 MiB
   （但只有真正创建 socketpair 时才 kmalloc，不是常驻）。
*/
#define KSOCK_UNIX_BUF_SIZE (64 * 1024)

typedef enum {
    KSOCK_FREE = 0,
    KSOCK_CREATED,
    KSOCK_BOUND,
    KSOCK_LISTENING,
    KSOCK_CONNECTING,
    KSOCK_CONNECTED,
    KSOCK_CLOSED,
} ksock_state_t;

typedef enum {
    KSOCK_TCP = 0,
    KSOCK_UDP,
    KSOCK_RAW,
    KSOCK_NETLINK,
    /*
       本地 socketpair 端。不经过 lwIP：数据只在自己的环形缓冲和
       peer 的环形缓冲之间搬，ksock_send/recv 仍然走同一套入口，
       所以 read/write 和 sendmsg/recvmsg 都自动可用。
    */
    KSOCK_UNIX,
} ksock_proto_t;

int ksock_create(int domain, int type, int protocol);
/*
   AF_UNIX socketpair。成功后 si_out[0]/si_out[1] 是两个已连接端的
   ksock 下标，调用方负责给它们各建一个 fd。
*/
int ksock_pair(int type, int protocol, int si_out[2]);
int ksock_bind(int si, uint32_t addr, uint16_t port);
int ksock_listen(int si, int backlog);
int ksock_accept(int si, uint32_t *out_addr, uint16_t *out_port, int flags);
int ksock_connect(int si, uint32_t addr, uint16_t port);
int ksock_send(int si, const void *buf, size_t len, int flags);
int ksock_recv(int si, void *buf, size_t len, int flags);
int ksock_sendto(int si, const void *buf, size_t len, int flags, uint32_t addr, uint16_t port);
int ksock_recvfrom(int si, void *buf, size_t len, int flags, uint32_t *out_addr, uint16_t *out_port);
int ksock_close(int si);
void ksock_ref(int si);
int ksock_shutdown(int si, int how);
int ksock_setsockopt(int si, int level, int optname, const void *optval, uint32_t optlen);
int ksock_getsockopt(int si, int level, int optname, void *optval, uint32_t *optlen);
int ksock_getsockname(int si, uint32_t *addr, uint16_t *port);
int ksock_getpeername(int si, uint32_t *addr, uint16_t *port);

bool ksock_poll_readable(int si);
bool ksock_poll_writable(int si);

/* rtnetlink socket（AF_NETLINK / NETLINK_ROUTE）；syscall 层用它决定
   sockaddr 的布局是 sockaddr_nl(12B) 还是 sockaddr_in(16B)。 */
bool ksock_is_netlink(int si);
uint32_t ksock_netlink_pid(int si);

#endif /* KERNEL_SYSCALL_NET_KSOCKET_H */
