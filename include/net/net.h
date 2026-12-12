/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

#ifndef NET_NET_H
#define NET_NET_H

#include "types.h"

void net_init(void);
void net_poll_once(void);
void net_poll_task(void *arg);

/* 由收包中断/驱动 ISR 调用：唤醒可能在 rt_event 上睡眠的 net-poll。 */
void net_poll_wakeup(void);

/* 实验用统计：net-poll 真实忙时间（不是 /proc/pid/stat 的 wall 时间）。 */
uint64_t net_poll_iters(void);
uint64_t net_poll_busy_ns(void);

/*
   lwIP 核心串行化。

   lwIP 是 NO_SYS=1 构建，raw API 完全不是线程安全的（memp/pbuf 池、
   TCP PCB、超时链表都是全局的）。内核里 ksocket 的系统调用路径和
   net-poll 任务会从不同 CPU 同时进 lwIP，必须用这把锁把**所有** lwIP
   调用串起来。锁是可重入的睡眠 mutex：持锁期间禁止 task_block，等待
   数据/缓冲时先用 net_core_unlock() 放开，睡醒后再拿回来。
*/
void net_core_lock(void);
void net_core_unlock(void);

/*
   当前网卡/地址快照，供 rtnetlink（busybox ip）读取。

   ip/netmask/gw 都是**网络字节序**的 u32（和 lwIP pcb 里存的一致），
   调用方按 4 个字节解释即可。
*/
typedef struct {
    char name[8];
    uint8_t mac[6];
    uint32_t ip;
    uint32_t netmask;
    uint32_t gw;
    uint32_t mtu;
    bool up;
    bool link_up;
    /* MIB2 接口计数（ifconfig / /proc/net/dev）。lwIP 的计数器是 u32，会回绕。 */
    uint32_t rx_packets;
    uint32_t tx_packets;
    uint32_t rx_bytes;
    uint32_t tx_bytes;
    /*
       lwIP 的接口序号（num+1），rtnetlink 的 ifi_index/ifa_index/
       RTA_OIF 用它。lo 是 1、av0 是 2 —— lo 由 lwip_init() 里的
       netif_init() 先加，av0 后加，这是 lwIP 的分配顺序。
    */
    uint8_t index;
    /* lo 用 ARPHRD_LOOPBACK + IFF_LOOPBACK，并且没有 MAC/广播地址。 */
    bool loop;
} net_info_t;

/* 有线 av0 的快照；返回 0 成功，-1 = 网络还没初始化 / av0 没起来 */
int net_get_info(net_info_t *out);

/* WiFi wl0 的快照；返回 0 表示已加入 lwIP 且拿到 IPv4 地址。 */
int net_get_wifi_info(net_info_t *out);

/* 当前默认 netif（av0 或 wl0）的快照，供 `ip route` 生成默认路由。 */
int net_get_default_info(net_info_t *out);

/*
   传统 AF_INET socket ioctl（ifconfig 用的 ifreq 接口）。

   cmd 是 SIOCGIFCONF/SIOCGIFFLAGS/SIOCGIFADDR/... 这些；uarg 是用户态
   struct ifreq（或 struct ifconf）指针，函数内部走 copy_*_user_bytes。
   返回 0 或 -errno；不认识的 cmd 返回 -ENOSYS（ioctl_handler 会落 ENOTTY）。
*/
int net_ifioctl(uint32_t cmd, void *uarg);

/* 按 lwIP interface index 切换默认 netif（只允许 av0 / wl0）。 */
int net_set_default_by_index(int index);

/*
   回环接口快照（127.0.0.1/8）。rtnetlink 用它把 lo 一起 dump 出来，
   这样 `ip addr` / `ip link` / `ip route` 与 Linux 观感一致。

   返回 0 成功；-1 = 网络还没初始化 / 没找到 lo0。
*/
int net_get_loop_info(net_info_t *out);

#endif /* NET_NET_H */
