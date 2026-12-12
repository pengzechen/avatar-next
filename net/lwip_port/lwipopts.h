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

#define LWIP_DHCP 1
/* 不做 ACD（地址冲突检测）：少一个 acd.c 依赖，DHCP 拿到 offer 直接绑定 */
#define LWIP_DHCP_DOES_ACD_CHECK 0
#define LWIP_DNS                 0
/* 允许 SO_REUSEADDR：python -m http.server 退出后立刻重启时，
   TIME_WAIT 的旧 pcb 不应把监听端口锁死（否则 bind 报 EADDRINUSE）。 */
#define SO_REUSE       1
#define LWIP_AUTOIP    0
#define LWIP_IGMP      0
#define LWIP_SOCKET    0
#define LWIP_NETCONN   0
#define LWIP_NETIF_API 0

/*
   ifconfig / /proc/net/dev 的接口收发计数。

   只开 per-netif 的 MIB2 计数器：lwIP 在 netif_loop_output / netif_poll
   里自动维护 lo 的收发，av0 的收发由 netif_avatar.c 补。LWIP_STATS=1 是
   MIB2_STATS 的前提（opt.h 在 LWIP_STATS=0 时会把 MIB2_STATS 强制成 0）；
   其它全局统计显式关掉，避免 LINK_STATS/IP_STATS 等在热路径上每包多一次
   全局累加。
*/
#define LWIP_STATS         1
#define MIB2_STATS         1
#define LINK_STATS         0
#define ETHARP_STATS       0
#define IP_STATS           0
#define IPFRAG_STATS       0
#define ICMP_STATS         0
#define IGMP_STATS         0
#define UDP_STATS          0
#define TCP_STATS          0
#define MEM_STATS          0
#define MEMP_STATS         0
#define SYS_STATS          0
#define IP6_STATS          0
#define ICMP6_STATS        0
#define IP6_FRAG_STATS     0
#define MLD6_STATS         0
#define ND6_STATS          0
#define LWIP_STATS_DISPLAY 0

#define LWIP_DEBUG 0

#define MEM_LIBC_MALLOC 0
#define MEMP_MEM_MALLOC 0
#define MEM_ALIGNMENT   8
/* 大文件下载（pip/scp）时 TX 侧会同时挂多个 pbuf；64 KiB 太小。 */
#define MEM_SIZE (512 * 1024)

/* 接收窗口 44*MSS≈62.7 KiB，需要足够的 pbuf 池来承接在途数据。 */
#define PBUF_POOL_SIZE    256
#define PBUF_POOL_BUFSIZE 1536

#define MEMP_NUM_PBUF           256
#define MEMP_NUM_TCP_PCB        32
#define MEMP_NUM_TCP_PCB_LISTEN 8
/* 至少 >= TCP_SND_QUEUELEN + 1；留足重传/接收侧 OOSEQ 的余量。 */
#define MEMP_NUM_TCP_SEG 256
#define MEMP_NUM_NETBUF  0
#define MEMP_NUM_NETCONN 0

#define TCP_MSS 1460
/* 32*MSS=46.7 KiB 的发送缓冲；对应队列至少 2*SND_BUF/MSS=64。 */
#define TCP_SND_BUF      (32 * TCP_MSS)
#define TCP_SND_QUEUELEN 128
/* 44*1460=64240 < 65535，避免依赖 TCP window scaling。 */
#define TCP_WND                    (44 * TCP_MSS)
#define TCP_LISTEN_BACKLOG         1
#define TCP_DEFAULT_LISTEN_BACKLOG 32

#define LWIP_NETIF_STATUS_CALLBACK 1
#define LWIP_NETIF_LINK_CALLBACK   1
#define LWIP_NETIF_HOSTNAME        0

/*
   回环接口（lo / 127.0.0.1）。

   lwIP 的 loopif 把发往 127.0.0.0/8 的包放进 netif->loop_first 队列，
   由 netif_poll() 再送回 ip_input()。NO_SYS=1 没有 tcpip 线程，所以
   唤醒/回收都靠应用主循环主动调用 —— net_poll_once() 里调了
   netif_poll_all()，别删。

   LWIP_HAVE_LOOPIF 一定要显式定义为 1：它默认是
   (LWIP_NETIF_LOOPBACK && !LWIP_SINGLE_NETIF)，虽然当前
   LWIP_SINGLE_NETIF=0 能算出 1，但显式写出来才能防止以后有人打开
   SINGLE_NETIF 时 lo 静默消失（症状是 127.0.0.1 的 connect/bind
   全部超时，而不是报错）。
*/
#define LWIP_NETIF_LOOPBACK 1
#define LWIP_HAVE_LOOPIF    1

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
