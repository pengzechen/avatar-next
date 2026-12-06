/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   mac80211_tx.c — TX 完成路径

   上游 TX 完成会调 ieee80211_tx_status_ni()；必须释放 skb，否则 RX
   泄漏修好之后 TX 又会泄漏。tx_info_clear_status 只是清 status。
*/

#include "rtw89_os.h"
#include "net/mac80211.h"

/* ── TX 完成（真实现）────────────────────────────────────────── */
/*
   上游 TX 完成会调这里；必须释放 skb，否则 RX skb 泄漏修好之后 TX
   又会泄漏。ieee80211_tx_info_clear_status 只是清 status，no-op。
*/
void ieee80211_tx_status_ni(struct ieee80211_hw *hw, struct sk_buff *skb)
{
    (void)hw;
    kfree_skb(skb);
}

void ieee80211_tx_info_clear_status(struct ieee80211_tx_info *info)
{
    (void)info;
}

void ieee80211_free_txskb(struct ieee80211_hw *hw, struct sk_buff *skb)
{
    (void)hw;
    kfree_skb(skb);
}
