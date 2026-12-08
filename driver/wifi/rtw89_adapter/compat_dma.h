/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   compat_dma.h — DMA 分配器与 skb 共享的常量

   kfree_skb() 把 skb->dma_size 原样交还给 dma_free_coherent()，所以
   skb 必须用和分配器完全相同的对齐粒度记账；两边各写一个 64 迟早会
   漂移，放这里一处定义。
*/

#ifndef DRIVER_WIFI_RTW89_ADAPTER_COMPAT_DMA_H
#define DRIVER_WIFI_RTW89_ADAPTER_COMPAT_DMA_H

#define RTW_DMA_ALIGN 64

#endif /* DRIVER_WIFI_RTW89_ADAPTER_COMPAT_DMA_H */
