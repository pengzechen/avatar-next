/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   stubs.c — 上游 rtw89 需要、但 Avatar 不实现 mac80211/cfg80211 的符号

   这些不是“完整 mac80211”，只是让编译进来的 rtw89 对象链接通过、并让
   当前 STA 路径继续工作的最小集合。返回 0/NULL 是占位值，不代表协议
   判断；需要协议语义的地方必须补真实实现。

   分组：
     1. cfg80211：BSS 遍历/信道定义/速率
     2. 802.11 帧类型判断（占位，风险最高）
     3. hw 生命周期/队列（不跑 mac80211 生命周期）
     4. TX 完成（真实现：释放 skb）
     5. BA/聚合（不支持）
     6. 信道频率（真实现）
     7. RX 交给自研 MLME（真实现）
     8. regd/SAR（未编译）
     9. ieee80211_ops 占位
*/

#include "rtw89_os.h"
#include "net/mac80211.h"

/* ── 1. cfg80211：BSS/信道/速率 ───────────────────────────────── */
int cfg80211_bss_iter(void)
{
    return 0;
}

int cfg80211_calculate_bitrate(void)
{
    return 0;
}

int cfg80211_chandef_create(void)
{
    return 0;
}

void *cfg80211_find_elem(void)
{
    return NULL;
}

/* ── 2. 802.11 帧类型判断（ABI 占位，不要依赖返回值）──────────── */
/*
   上游会拿这些判断 beacon/data/mgmt；当前全部返回 0。我们的 RX
   路径不依赖它们（ieee80211_rx_napi 直接交给 MLME），但将来若启用
   上游的 TX/RX 分类，必须补真实实现，否则帧会被误判。

   签名保持“无原型兼容”：mac80211.h 没有声明这些调用点，不要在这里
   增加参数或逻辑，先维持 ABI。
*/
int ieee80211_beacon_get_tim(void)
{
    return 0;
}

int ieee80211_hdrlen(void)
{
    return 0;
}

int ieee80211_has_a4(void)
{
    return 0;
}

int ieee80211_is_beacon(void)
{
    return 0;
}

int ieee80211_is_data(void)
{
    return 0;
}

int ieee80211_is_data_qos(void)
{
    return 0;
}

int ieee80211_is_mgmt(void)
{
    return 0;
}

int ieee80211_is_nullfunc(void)
{
    return 0;
}

int ieee80211_is_trigger(void)
{
    return 0;
}

/* ── 3. hw 生命周期/队列（不跑 mac80211 生命周期）──────────────── */
int ieee80211_register_hw(void)
{
    return 0;
}

int ieee80211_unregister_hw(void)
{
    return 0;
}

int ieee80211_restart_hw(void)
{
    return 0;
}

int ieee80211_scan_completed(void)
{
    return 0;
}

int ieee80211_stop_queues(void)
{
    return 0;
}

int ieee80211_wake_queues(void)
{
    return 0;
}

int ieee80211_queue_work(void)
{
    return 0;
}

int ieee80211_queue_delayed_work(void)
{
    return 0;
}

int ieee80211_iterate_active_interfaces_atomic(void)
{
    return 0;
}

int ieee80211_iterate_stations_atomic(void)
{
    return 0;
}

int ieee80211_iter_keys_rcu(void)
{
    return 0;
}

int ieee80211_next_txq(void)
{
    return 0;
}

int ieee80211_return_txq(void)
{
    return 0;
}

int ieee80211_txq_get_depth(void)
{
    return 0;
}

int ieee80211_txq_schedule_start(void)
{
    return 0;
}

int ieee80211_txq_schedule_end(void)
{
    return 0;
}

int ieee80211_tx_dequeue_ni(void)
{
    return 0;
}

/* 上游构造管理帧时用；我们自己的 MLME 手工组帧，不用这些 helper。 */
int ieee80211_nullfunc_get(void)
{
    return 0;
}

int ieee80211_probereq_get(void)
{
    return 0;
}

/* ── 4. TX 完成（真实现）──────────────────────────────────────── */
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

/* ── 5. BA/聚合（不支持）──────────────────────────────────────── */
int ieee80211_start_tx_ba_session(void)
{
    return 0;
}

int ieee80211_stop_tx_ba_session(void)
{
    return 0;
}

/* ── 6. 信道频率（真实现）────────────────────────────────────── */
int ieee80211_channel_to_frequency(int chan, int band)
{
    if (band == NL80211_BAND_2GHZ) {
        if (chan == 14)
            return 2484;
        return 2407 + chan * 5;
    }
    if (band == NL80211_BAND_5GHZ)
        return 5000 + chan * 5;
    return 0;
}

/* ── 7. RX 交给自研 MLME（真实现）────────────────────────────── */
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

/* ── 8. regd/SAR（未编译）─────────────────────────────────────── */
int rtw89_query_sar(void)
{
    return 0;
}

int rtw89_regd_init(void)
{
    return 0;
}

int rtw89_regd_notifier(void)
{
    return 0;
}

const unsigned char rtw89_sar_capa[256] = { 0 };

/* ── 9. ieee80211_ops 占位 ────────────────────────────────────── */
/*
   core.h 里 extern 的 ops 表。上游定义在 mac80211.c（我们没编），
   probe 只需要一个非 NULL 的 ops 拷贝；真正的 start/tx 回调不走这里。
*/
const struct ieee80211_ops rtw89_ops = { 0 };
