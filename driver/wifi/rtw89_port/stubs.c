/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   stubs.c — 非 FWDL 路径上的 mac80211/cfg80211 符号占位

   M1 阶段只跑 PCIe/MAC/FWDL，不跑 scan/tx/rx/MLME，所以这些函数
   只要"链接得上、不崩"就行。后面自研 MLME 时会逐个替换。

   注意：部分调用点在编译时没有原型（我们的 mac80211.h 只提供类型），
   所以这里统一用最简单的签名。ABI 上返回值/参数都不参与 FWDL 路径。
*/

#include "rtw89_os.h"
#include "net/mac80211.h"

/* cfg80211 */
int cfg80211_bss_iter(void) { return 0; }
int cfg80211_calculate_bitrate(void) { return 0; }
int cfg80211_chandef_create(void) { return 0; }
void *cfg80211_find_elem(void) { return NULL; }

/* ieee80211 helpers */
int ieee80211_beacon_get_tim(void) { return 0; }
int ieee80211_hdrlen(void) { return 0; }
int ieee80211_has_a4(void) { return 0; }
int ieee80211_is_beacon(void) { return 0; }
int ieee80211_is_data(void) { return 0; }
int ieee80211_is_data_qos(void) { return 0; }
int ieee80211_is_mgmt(void) { return 0; }
int ieee80211_is_nullfunc(void) { return 0; }
int ieee80211_is_trigger(void) { return 0; }

/* 生命周期/队列：不跑，返回成功 */
int ieee80211_register_hw(void) { return 0; }
int ieee80211_unregister_hw(void) { return 0; }
int ieee80211_restart_hw(void) { return 0; }
int ieee80211_scan_completed(void) { return 0; }
int ieee80211_stop_queues(void) { return 0; }
int ieee80211_wake_queues(void) { return 0; }
int ieee80211_queue_work(void) { return 0; }
int ieee80211_queue_delayed_work(void) { return 0; }
int ieee80211_iterate_active_interfaces_atomic(void) { return 0; }
int ieee80211_iterate_stations_atomic(void) { return 0; }
int ieee80211_iter_keys_rcu(void) { return 0; }
int ieee80211_next_txq(void) { return 0; }
int ieee80211_return_txq(void) { return 0; }
int ieee80211_txq_get_depth(void) { return 0; }
int ieee80211_txq_schedule_start(void) { return 0; }
int ieee80211_txq_schedule_end(void) { return 0; }
int ieee80211_tx_dequeue_ni(void) { return 0; }
int ieee80211_tx_status_ni(void) { return 0; }
int ieee80211_tx_info_clear_status(void) { return 0; }
int ieee80211_free_txskb(void) { return 0; }
int ieee80211_nullfunc_get(void) { return 0; }
int ieee80211_probereq_get(void) { return 0; }
int ieee80211_start_tx_ba_session(void) { return 0; }
int ieee80211_stop_tx_ba_session(void) { return 0; }

/* ── RX 观测：M2b 用来确认 beacon 真的进来了 ───────────────────── */
u32 rtw89_rx_frames;
u32 rtw89_rx_beacons;
u8 rtw89_rx_bssid[6];
u8 rtw89_rx_ssid[33];
u8 rtw89_rx_ssid_len;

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

void ieee80211_rx_napi(struct ieee80211_hw *hw, struct ieee80211_sta *sta,
                       struct sk_buff *skb, struct napi_struct *napi)
{
    (void)hw;
    (void)sta;
    (void)napi;

    if (!skb || !skb->data || skb->len < 24)
        return;

    u8 *p = skb->data;
    u16 fc = (u16)(p[0] | (p[1] << 8));

    rtw89_rx_frames++;

    /* beacon: type=mgmt(0), subtype=8 -> fc & 0x00fc == 0x0080 */
    if ((fc & 0x00fc) != 0x0080)
        return;

    rtw89_rx_beacons++;
    memcpy(rtw89_rx_bssid, p + 16, 6);

    if (skb->len >= 36 + 2) {
        u8 *ie = p + 36;
        u8 *end = p + skb->len;
        while (ie + 2 <= end) {
            u8 id = ie[0];
            u8 len = ie[1];
            if (ie + 2 + len > end)
                break;
            if (id == 0 && len <= 32) {
                memcpy(rtw89_rx_ssid, ie + 2, len);
                rtw89_rx_ssid[len] = 0;
                rtw89_rx_ssid_len = len;
                break;
            }
            ie += 2 + len;
        }
    }

    if (rtw89_rx_beacons == 1)
        KLOG_INFO("[rtw89] first beacon: bssid=%02x:%02x:%02x:%02x:%02x:%02x ssid=%s\n",
                  rtw89_rx_bssid[0], rtw89_rx_bssid[1], rtw89_rx_bssid[2], rtw89_rx_bssid[3],
                  rtw89_rx_bssid[4], rtw89_rx_bssid[5], rtw89_rx_ssid);
}

/* regd/sar：regd.c 和 sar.c 没编进来（法规/功率特性），先占位 */
int rtw89_query_sar(void) { return 0; }
int rtw89_regd_init(void) { return 0; }
int rtw89_regd_notifier(void) { return 0; }

const unsigned char rtw89_sar_capa[256] = {0};

/*
   core.h 里 extern 的 ops 表。上游定义在 mac80211.c（我们没编），
   probe 只需要一个非 NULL 的 ops 拷贝；真正的 start/tx 回调在 M1 不走。
*/
const struct ieee80211_ops rtw89_ops = {0};
