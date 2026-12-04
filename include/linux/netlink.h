/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   include/linux/netlink.h — Linux netlink ABI（当前只实现 rtnetlink 的只读 dump）

   布局与 Linux 64 位 ABI 一致：
     nlmsghdr      16 字节
     sockaddr_nl   12 字节
     ifinfomsg     16 字节
     ifaddrmsg      8 字节
     rtmsg         12 字节
     rtattr         4 字节 + payload

   这些结构同时被内核（kernel/linux/net/netlink.c）和 socket syscall 层使用。
*/

#ifndef KERNEL_LINUX_NETLINK_H
#define KERNEL_LINUX_NETLINK_H

#include "types.h"

#define AF_NETLINK    16
#define AF_PACKET     17
#define NETLINK_ROUTE 0

/* nlmsghdr.nlmsg_type */
#define NLMSG_NOOP    1
#define NLMSG_ERROR   2
#define NLMSG_DONE    3
#define NLMSG_OVERRUN 4

#define RTM_NEWLINK  16
#define RTM_DELLINK  17
#define RTM_GETLINK  18
#define RTM_NEWADDR  20
#define RTM_DELADDR  21
#define RTM_GETADDR  22
#define RTM_NEWROUTE 24
#define RTM_DELROUTE 25
#define RTM_GETROUTE 26
#define RTM_NEWNEIGH 28
#define RTM_DELNEIGH 29
#define RTM_GETNEIGH 30

/* nlmsghdr.nlmsg_flags */
#define NLM_F_REQUEST 0x01
#define NLM_F_MULTI   0x02
#define NLM_F_ACK     0x04
#define NLM_F_ROOT    0x100
#define NLM_F_MATCH   0x200
#define NLM_F_DUMP    (NLM_F_ROOT | NLM_F_MATCH)

/* rtattr.rta_type */
#define IFLA_ADDRESS   1
#define IFLA_BROADCAST 2
#define IFLA_IFNAME    3
#define IFLA_MTU       4
#define IFLA_OPERSTATE 16

#define IFA_ADDRESS     1
#define IFA_LOCAL       2
#define IFA_LABEL       3
#define IFA_BROADCAST   4
#define IFA_FLAGS       8
#define IFA_CACHEINFO   6
#define IFA_F_PERMANENT 0x80

#define RTA_DST     1
#define RTA_OIF     4
#define RTA_GATEWAY 5
#define RTA_PREFSRC 7
#define RTA_TABLE   15

/* rtmsg 字段值 */
#define RT_TABLE_MAIN     254
#define RTPROT_BOOT       3
#define RTPROT_KERNEL     2
#define RT_SCOPE_UNIVERSE 0
#define RT_SCOPE_LINK     253
#define RT_SCOPE_HOST     254
#define RTN_UNICAST       1

/* ifinfomsg.ifi_type / flags */
#define ARPHRD_ETHER    1
#define ARPHRD_LOOPBACK 772
#define IFF_UP          0x1
#define IFF_BROADCAST   0x2
#define IFF_LOOPBACK    0x8
#define IFF_RUNNING     0x40
#define IFF_MULTICAST   0x1000
#define IFF_LOWER_UP    0x10000

#define NLMSG_ALIGNTO     4U
#define NLMSG_ALIGN(len)  (((len) + NLMSG_ALIGNTO - 1) & ~(NLMSG_ALIGNTO - 1))
#define NLMSG_HDRLEN      ((int)NLMSG_ALIGN(sizeof(struct nlmsghdr)))
#define NLMSG_LENGTH(len) ((len) + NLMSG_HDRLEN)
#define RTA_ALIGN(len)    NLMSG_ALIGN(len)
#define RTA_LENGTH(len)   (RTA_ALIGN(sizeof(struct rtattr)) + (len))

#define NLMSG_DATA(h)      ((void *)(((char *)(h)) + NLMSG_HDRLEN))
#define NLMSG_NEXT(h, len) ((h) = (struct nlmsghdr *)((char *)(h) + NLMSG_ALIGN((h)->nlmsg_len)))
#define RTA_DATA(rta)      ((void *)(((char *)(rta)) + RTA_ALIGN(sizeof(struct rtattr))))
#define RTA_PAYLOAD(rta)   ((int)((rta)->rta_len) - RTA_ALIGN(sizeof(struct rtattr)))

struct sockaddr_nl {
    uint16_t nl_family;
    uint16_t nl_pad;
    uint32_t nl_pid;
    uint32_t nl_groups;
};

struct nlmsghdr {
    uint32_t nlmsg_len;
    uint16_t nlmsg_type;
    uint16_t nlmsg_flags;
    uint32_t nlmsg_seq;
    uint32_t nlmsg_pid;
};

struct nlmsgerr {
    int32_t error;
    struct nlmsghdr msg;
};

struct rtattr {
    uint16_t rta_len;
    uint16_t rta_type;
};

struct ifinfomsg {
    uint8_t ifi_family;
    uint8_t __ifi_pad;
    uint16_t ifi_type;
    int32_t ifi_index;
    uint32_t ifi_flags;
    uint32_t ifi_change;
};

struct ifaddrmsg {
    uint8_t ifa_family;
    uint8_t ifa_prefixlen;
    uint8_t ifa_flags;
    uint8_t ifa_scope;
    uint32_t ifa_index;
};

struct ifa_cacheinfo {
    uint32_t ifa_prefered;
    uint32_t ifa_valid;
    uint32_t cstamp;
    uint32_t tstamp;
};

struct rtmsg {
    uint8_t rtm_family;
    uint8_t rtm_dst_len;
    uint8_t rtm_src_len;
    uint8_t rtm_tos;
    uint8_t rtm_table;
    uint8_t rtm_protocol;
    uint8_t rtm_scope;
    uint8_t rtm_type;
    uint32_t rtm_flags;
};

struct rtgenmsg {
    uint8_t rtgen_family;
};

#endif /* KERNEL_LINUX_NETLINK_H */
