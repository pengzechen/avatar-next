/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   driver/wifi/rtw89_adapter/adapter.h — 板级驱动与 rtw89 适配层之间的接口

   原来 rtl8852be.c 在函数体里写 extern 声明（smoke test、adapter_probe），
   probe.c 又各自 extern 一遍；两边任何一侧改签名都只能靠链接期发现。
   这里集中声明，板级驱动只 include 这一个头。

   注意：这里不暴露 struct rtw89_dev 等上游类型，保持“板级驱动不需要
   知道 rtw89 内部结构”的边界；需要 hw 指针的接口用 void *。
*/

#ifndef DRIVER_WIFI_RTW89_ADAPTER_ADAPTER_H
#define DRIVER_WIFI_RTW89_ADAPTER_ADAPTER_H

#include "types.h"
#include "wifi_log.h"

/*
   板级入口：把 config 窗口和重定位后的 BAR2 交给适配层，内部会跑
   rtw89_pci_probe()、core_start、wifi_station_start()（同步，含扫描/关联）。
   返回 0 表示这一步没有失败；连接结果看 rtw89_adapter_status_dump()。
*/
int rtw89_adapter_probe(uintptr_t cfg_va, uintptr_t bar2_va);

bool rtw89_adapter_ok(void);
bool rtw89_adapter_started(void);

/* 把 probe/start 状态追加到 dump；不负责 netdev/stage 行。 */
void rtw89_adapter_status_dump(struct wifi_dump *d);

/* hci.c：在 BAR2 上读两个已知寄存器，证明上游 rtw89_read32 路径可用。 */
void rtw89_adapter_smoke_test(uintptr_t mmio_va);

/* smoke test 结果；/proc/wifi 的 "port:" 行会显示。 */
extern uint32_t rtw89_smoke_iso;
extern uint32_t rtw89_smoke_cfg1;
extern bool rtw89_smoke_ok;

#endif /* DRIVER_WIFI_RTW89_ADAPTER_ADAPTER_H */
