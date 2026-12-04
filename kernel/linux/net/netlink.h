/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   kernel/linux/net/netlink.h — rtnetlink socket 的内核状态

   netlink socket 的收发在 kernel/linux/net/netlink.c；本头只暴露 ksocket
   需要的字段和入口。当前实现是**只读 dump**（RTM_GETLINK/GETADDR/GETROUTE），
   够 busybox 的 `ip addr` / `ip link` / `ip route` 使用。
*/

#ifndef KERNEL_LINUX_NET_NETLINK_H
#define KERNEL_LINUX_NET_NETLINK_H

#include "types.h"

typedef struct {
    uint8_t *buf;  /* 本次请求生成的响应（多个 nlmsghdr + NLMSG_DONE） */
    uint32_t len;  /* 响应总长 */
    uint32_t pos;  /* 已读位置 */
    uint32_t pid;  /* bind 时记录；getsockname 回填 */
} netlink_sock_t;

int netlink_bind(netlink_sock_t *nl, uint32_t pid);
int netlink_send(netlink_sock_t *nl, const void *buf, size_t len);
int netlink_recv(netlink_sock_t *nl, void *buf, size_t len);
void netlink_close(netlink_sock_t *nl);
bool netlink_readable(const netlink_sock_t *nl);
uint32_t netlink_pid(const netlink_sock_t *nl);

#endif /* KERNEL_LINUX_NET_NETLINK_H */
