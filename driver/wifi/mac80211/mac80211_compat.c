/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   mac80211_compat.c — mac80211/cfg80211 的链接占位

   这些函数让编译进来的 rtw89 对象链接通过。它们不是完整的 mac80211：
   返回 0/NULL 是占位值，不代表协议判断。真正的 RX/TX 在
   mac80211_rx.c / mac80211_tx.c；信道频率是真实现。

   参数表的唯一权威是 net/mac80211.h 末尾的原型（按上游 Linux 6.2.15
   抄的）。**函数的返回类型必须和原型一致**：以前这些占位写成
   `int f(void)`，调用点没有原型、按隐式 int 处理，于是
   ieee80211_tx_dequeue_ni()/skb_copy() 这类返回指针的调用被截断成
   32 位再符号扩展（rtw89_os.h 顶部记的 M1d 崩溃）。

   占位实现不读参数，所以参数名一律省略 —— 既避免
   -Wunused-parameter，也防止有人误以为某个参数“有意义”。
   返回值里 0 表示 false/0/NULL，指针的占位一律 NULL。

   分组：
     1. cfg80211：BSS 遍历/信道定义/速率（占位）
     2. 802.11 帧类型判断（ABI 占位，风险最高）
     3. hw 生命周期/队列（不跑 mac80211 生命周期）
     4. BA/聚合（不支持）
     5. 信道频率（真实现）
     6. regd/SAR（未编译）
     7. ieee80211_ops 占位
*/

#include "rtw89_os.h"
#include "net/mac80211.h"

/* ── 1. cfg80211：BSS/信道/速率 ───────────────────────────────── */
void cfg80211_bss_iter(struct wiphy *, struct cfg80211_chan_def *,
                       void (*)(struct wiphy *, struct cfg80211_bss *, void *), void *)
{}

u32 cfg80211_calculate_bitrate(struct rate_info *)
{
    return 0;
}

void cfg80211_chandef_create(struct cfg80211_chan_def *, struct ieee80211_channel *, int)
{}

const struct element *cfg80211_find_elem(u8, const u8 *, int)
{
    return NULL;
}

/* ── 2. 802.11 帧类型判断（ABI 占位，不要依赖返回值）──────────── */
/*
   上游会拿这些判断 beacon/data/mgmt；当前全部返回 0。我们的 RX
   路径不依赖它们（ieee80211_rx_napi 直接交给 MLME），但将来若启用
   上游的 TX/RX 分类，必须补真实实现，否则帧会被误判。
*/
struct sk_buff *ieee80211_beacon_get_tim(struct ieee80211_hw *, struct ieee80211_vif *, u16 *, u16 *, unsigned int)
{
    return NULL;
}

struct sk_buff *ieee80211_pspoll_get(struct ieee80211_hw *, struct ieee80211_vif *)
{
    return NULL;
}

struct sk_buff *ieee80211_proberesp_get(struct ieee80211_hw *, struct ieee80211_vif *)
{
    return NULL;
}

struct sk_buff *ieee80211_nullfunc_get(struct ieee80211_hw *, struct ieee80211_vif *, int, bool)
{
    return NULL;
}

struct sk_buff *ieee80211_probereq_get(struct ieee80211_hw *, const u8 *, const u8 *, size_t, size_t)
{
    return NULL;
}

bool ieee80211_has_a4(__le16)
{
    return false;
}

unsigned int ieee80211_hdrlen(__le16)
{
    return 0;
}

bool ieee80211_is_beacon(__le16)
{
    return false;
}

bool ieee80211_is_data(__le16)
{
    return false;
}

bool ieee80211_is_data_qos(__le16)
{
    return false;
}

bool ieee80211_is_mgmt(__le16)
{
    return false;
}

bool ieee80211_is_nullfunc(__le16)
{
    return false;
}

bool ieee80211_is_trigger(__le16)
{
    return false;
}

/* ── 3. hw 生命周期/队列（不跑 mac80211 生命周期）──────────────── */
int ieee80211_register_hw(struct ieee80211_hw *)
{
    return 0;
}

void ieee80211_unregister_hw(struct ieee80211_hw *)
{}

void ieee80211_restart_hw(struct ieee80211_hw *)
{}

void ieee80211_scan_completed(struct ieee80211_hw *, struct cfg80211_scan_info *)
{}

void ieee80211_stop_queues(struct ieee80211_hw *)
{}

void ieee80211_wake_queues(struct ieee80211_hw *)
{}

void ieee80211_queue_work(struct ieee80211_hw *, struct work_struct *)
{}

void ieee80211_queue_delayed_work(struct ieee80211_hw *, struct delayed_work *, unsigned long)
{}

void ieee80211_iterate_active_interfaces_atomic(struct ieee80211_hw *, u32,
                                                void (*)(void *, u8 *, struct ieee80211_vif *), void *)
{}

void ieee80211_iterate_stations_atomic(struct ieee80211_hw *, void (*)(void *, struct ieee80211_sta *), void *)
{}

void ieee80211_iter_keys_rcu(struct ieee80211_hw *, struct ieee80211_vif *,
                             void (*)(struct ieee80211_hw *, struct ieee80211_vif *, struct ieee80211_sta *,
                                      struct ieee80211_key_conf *, void *),
                             void *)
{}

struct ieee80211_txq *ieee80211_next_txq(struct ieee80211_hw *, u8)
{
    return NULL;
}

void ieee80211_return_txq(struct ieee80211_hw *, struct ieee80211_txq *, bool)
{}

void ieee80211_txq_get_depth(struct ieee80211_txq *, unsigned long *, unsigned long *)
{}

void ieee80211_txq_schedule_start(struct ieee80211_hw *, u8)
{}

void ieee80211_txq_schedule_end(struct ieee80211_hw *, u8)
{}

struct sk_buff *ieee80211_tx_dequeue_ni(struct ieee80211_hw *, struct ieee80211_txq *)
{
    return NULL;
}

/* ── 4. BA/聚合（不支持）──────────────────────────────────────── */
int ieee80211_start_tx_ba_session(struct ieee80211_sta *, u16, u16)
{
    return 0;
}

int ieee80211_stop_tx_ba_session(struct ieee80211_sta *, u16)
{
    return 0;
}

/* ── 5. 信道频率（真实现）────────────────────────────────────── */
u32 ieee80211_channel_to_frequency(u32 chan, enum nl80211_band band)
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

/* ── 6. regd/SAR（未编译）─────────────────────────────────────── */
/*
   regd.c/sar.c 没有编进当前子集；这三个符号是 core.c / core.h 的链接
   占位。它们的原型在 vendored core.h / sar.h 里（带 rtwdev/notifier
   参数），而本文件不 include core.h，所以定义写成 (void) 形式 ——
   AArch64 上多传的参数被忽略，返回 0 表示“成功/无法规数据”。
   注意这些占位**不是**按 core.h 的原型编译的：一旦 regd/SAR 变成
   真实现，必须把定义改成与 core.h 一致的签名。
*/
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

/* ── 7. ieee80211_ops 占位 ────────────────────────────────────── */
/*
   core.h 里 extern 的 ops 表。上游定义在 mac80211.c（我们没编），
   probe 只需要一个非 NULL 的 ops 拷贝；真正的 start/tx 回调不走这里。
*/
const struct ieee80211_ops rtw89_ops = { 0 };
