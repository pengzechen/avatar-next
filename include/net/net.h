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
} net_info_t;

/* 返回 0 成功；-1 = 网络还没初始化 / 没有默认 netif */
int net_get_info(net_info_t *out);

#endif /* NET_NET_H */
