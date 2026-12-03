/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

#ifndef NET_NET_H
#define NET_NET_H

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

#endif /* NET_NET_H */
