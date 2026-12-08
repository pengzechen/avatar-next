/* SPDX-License-Identifier: MIT */
#ifndef RTW89_VENDOR_H
#define RTW89_VENDOR_H

/*
   vendor.h — 一次性 include 我们胶水层用到的 vendored rtw89 头
   （driver/wifi/rtw89/，Linux 6.2.15 原样收编）

   为什么要这一层：上游这些头里到处是“未使用的参数/变量”
   （rtw89_core_txq_init() 的 rtwdev、debug.h 里 CONFIG_RTW89_DEBUGMSG
   关掉时的 static inline 桩、pci.h 里的 info ...）。Linux 自己用
   -Wno-unused-parameter 编译，所以上游看不到这些警告；这些头被我们的
   .c include 时就会报出来。

   两条约束决定做法：
     1. 不给整个 .c 关 -Wunused-parameter —— 我们自己代码漏用参数是
        真信号（见 fs/ext4/port/fs_lock.c 的教训）；
     2. 不改上游文件 —— rtw89/ 是原样收编的，见 driver/wifi/rtw89/README.md。
   所以用 pragma 只覆盖“解析 vendored 头”这一段，include 完立刻 pop。

   只压这两类纯风格警告。**不要**在这里加 -Wno-implicit-function-declaration
   或 -Wno-int-conversion：那两类在这棵树里真的抓到过 32 位指针截断
   （见 rtw89_os.h “运行期函数原型”的注释）。
*/
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wunused-variable"

#include "core.h"  /* struct rtw89_dev 等全部核心类型 */
#include "reg.h"
#include "chan.h"
#include "txrx.h"
#include "pci.h"
#include "mac.h"
#include "fw.h"
#include "cam.h"
#include "debug.h"

#pragma GCC diagnostic pop

#endif /* RTW89_VENDOR_H */
