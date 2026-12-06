/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   mac80211_rx.c — 把上游 RX 交给自研 MLME

   mac80211 的 ieee80211_rx_napi() 会接管并释放 skb；我们的 MLME 只做
   同步解析，所以解析完必须自己 kfree_skb()，否则 RX 环每帧泄漏一个
   ~4 KB DMA skb。
*/

#include "rtw89_os.h"
#include "net/mac80211.h"

/* ── RX 交给自研 MLME（真实现）───────────────────────────────── */
void rtw89_mlme_rx_mgmt(const uint8_t *p, unsigned int len);

void ieee80211_rx_napi(struct ieee80211_hw *hw, struct ieee80211_sta *sta, struct sk_buff *skb,
                       struct napi_struct *napi)
{
    (void)hw;
    (void)sta;
    (void)napi;

    if (!skb)
        return;

    if (skb->data && skb->len >= 24)
        rtw89_mlme_rx_mgmt(skb->data, skb->len);

    /*
        mac80211 的 ieee80211_rx_napi() 会接管并释放 skb；我们只做同步
       MLME 解析，必须自己归还。否则 RX 环每收一帧就漏一个 ~4 KB 的
       DMA skb（beacon 每秒 ~10 个），几分钟后 TX alloc_skb() 就会
       -ENOMEM，表现为 `tx eth ERR -12` / `ping: sendto: No buffer space
       available`。
    */
    kfree_skb(skb);
}
