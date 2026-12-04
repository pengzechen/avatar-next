/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

#ifndef LWIPOPTS_H
#define LWIPOPTS_H

#define NO_SYS               1
#define SYS_LIGHTWEIGHT_PROT 0

#define LWIP_IPV4     1
#define LWIP_IPV6     0
#define LWIP_ARP      1
#define LWIP_ETHERNET 1
#define LWIP_ICMP     1
#define LWIP_TCP      1
#define LWIP_UDP      1
#define LWIP_RAW      1

#define LWIP_DHCP      0
#define LWIP_DNS       0
/* 允许 SO_REUSEADDR：python -m http.server 退出后立刻重启时，
   TIME_WAIT 的旧 pcb 不应把监听端口锁死（否则 bind 报 EADDRINUSE）。 */
#define SO_REUSE       1
#define LWIP_AUTOIP    0
#define LWIP_IGMP      0
#define LWIP_SOCKET    0
#define LWIP_NETCONN   0
#define LWIP_NETIF_API 0

#define LWIP_STATS 0
#define LWIP_DEBUG 0

#define MEM_LIBC_MALLOC 0
#define MEMP_MEM_MALLOC 0
#define MEM_ALIGNMENT   8
/* 大文件下载（pip/scp）时 TX 侧会同时挂多个 pbuf；64 KiB 太小。 */
#define MEM_SIZE        (512 * 1024)

/* 接收窗口 44*MSS≈62.7 KiB，需要足够的 pbuf 池来承接在途数据。 */
#define PBUF_POOL_SIZE    256
#define PBUF_POOL_BUFSIZE 1536

#define MEMP_NUM_PBUF           256
#define MEMP_NUM_TCP_PCB        32
#define MEMP_NUM_TCP_PCB_LISTEN 8
/* 至少 >= TCP_SND_QUEUELEN + 1；留足重传/接收侧 OOSEQ 的余量。 */
#define MEMP_NUM_TCP_SEG        256
#define MEMP_NUM_NETBUF         0
#define MEMP_NUM_NETCONN        0

#define TCP_MSS                    1460
/* 32*MSS=46.7 KiB 的发送缓冲；对应队列至少 2*SND_BUF/MSS=64。 */
#define TCP_SND_BUF                (32 * TCP_MSS)
#define TCP_SND_QUEUELEN           128
/* 44*1460=64240 < 65535，避免依赖 TCP window scaling。 */
#define TCP_WND                    (44 * TCP_MSS)
#define TCP_LISTEN_BACKLOG         1
#define TCP_DEFAULT_LISTEN_BACKLOG 32

#define LWIP_NETIF_STATUS_CALLBACK 1
#define LWIP_NETIF_LINK_CALLBACK   1
#define LWIP_NETIF_HOSTNAME        0

#define CHECKSUM_GEN_IP     1
#define CHECKSUM_GEN_UDP    1
#define CHECKSUM_GEN_TCP    1
#define CHECKSUM_GEN_ICMP   1
#define CHECKSUM_CHECK_IP   1
#define CHECKSUM_CHECK_UDP  1
#define CHECKSUM_CHECK_TCP  1
#define CHECKSUM_CHECK_ICMP 1

#define LWIP_PLATFORM_BYTESWAP 1
#define LWIP_PLATFORM_HTONS(x) __builtin_bswap16(x)
#define LWIP_PLATFORM_HTONL(x) __builtin_bswap32(x)

#endif /* LWIPOPTS_H */
