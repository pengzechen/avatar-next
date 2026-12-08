/* SPDX-License-Identifier: MIT */
#ifndef RTW89_NET_MAC80211_H
#define RTW89_NET_MAC80211_H
#include "rtw89_os.h"

/*
   前向声明：上游 rtw89/core.h 有以这些结构为参数的函数指针和原型。
   不先声明的话，每出现一次都会被当成“参数列表里新声明的结构”，于是
   (a) GCC 报 declared inside parameter list，(b) 同一个结构在不同原型里
   成为互不兼容的类型（-Wincompatible-pointer-types，例如
   rtw89_regd_init() 的回调参数）。
*/
struct ieee80211_scan_request;
struct regulatory_request;
struct cfg80211_sar_specs;

#define IEEE80211_NUM_TIDS                      16
#define IEEE80211_NUM_ACS                       4
#define IEEE80211_MAX_SSID_LEN                  32
#define IEEE80211_MAX_CHAINS                    4
#define IEEE80211_MAX_AMPDU_BUF                 0x100
#define IEEE80211_MAX_AMPDU_BUF_HE              0x100
#define IEEE80211_MAX_AMPDU_BUF_EHT             0x100
#define IEEE80211_MAX_QUEUES                    16
#define IEEE80211_MAX_DATA_LEN                  2304
#define IEEE80211_HT_CTL_LEN                    4
#define IEEE80211_HW_SUPPORTS_PS                BIT(0)
#define IEEE80211_HW_SUPPORTS_DYNAMIC_PS        BIT(1)
#define IEEE80211_HW_SUPPORTS_MULTI_BSSID       BIT(2)
#define IEEE80211_HW_SUPPORTS_AMSDU_IN_AMPDU    BIT(3)
#define IEEE80211_HW_SUPPORT_FAST_XMIT          BIT(4)
#define IEEE80211_HW_TX_AMSDU                   BIT(5)
#define IEEE80211_HW_WANT_MONITOR_VIF           BIT(6)
#define IEEE80211_HW_AMPDU_AGGREGATION          BIT(7)
#define IEEE80211_HW_HAS_RATE_CONTROL           BIT(8)
#define IEEE80211_HW_MFP_CAPABLE                BIT(9)
#define IEEE80211_HW_REPORTS_TX_ACK_STATUS      BIT(10)
#define IEEE80211_HW_SIGNAL_DBM                 BIT(11)
#define IEEE80211_HW_RX_INCLUDES_FCS            BIT(12)
#define IEEE80211_HW_SINGLE_SCAN_ON_ALL_BANDS   BIT(13)
#define ieee80211_hw_set(hw, fl)                ((hw)->flags |= IEEE80211_HW_##fl)
#define IEEE80211_QOS_CTL_TAG1D_MASK            GENMASK(7, 5)
#define IEEE80211_HT_MPDU_DENSITY_NONE          0
#define IEEE80211_VHT_CAP_MAX_MPDU_LENGTH_11454 BIT(2)
#define IEEE80211_TRIGGER_TYPE_MASK             GENMASK(3, 0)

#define RX_ENC_LEGACY       0
#define RX_ENC_HT           1
#define RX_ENC_VHT          2
#define RX_ENC_HE           3
#define RX_ENC_EHT          4
#define IEEE80211_CONF_IDLE BIT(2)

#define WLAN_CIPHER_SUITE_WEP40    0x000FAC01
#define WLAN_CIPHER_SUITE_TKIP     0x000FAC02
#define WLAN_CIPHER_SUITE_CCMP     0x000FAC04
#define WLAN_CIPHER_SUITE_WEP104   0x000FAC05
#define WLAN_CIPHER_SUITE_GCMP     0x000FAC08
#define WLAN_CIPHER_SUITE_GCMP_256 0x000FAC09
#define WLAN_CIPHER_SUITE_CCMP_256 0x000FAC0A

#define WIPHY_FLAG_AP_UAPSD            BIT(0)
#define WIPHY_FLAG_SUPPORTS_TDLS       BIT(1)
#define WIPHY_FLAG_TDLS_EXTERNAL_SETUP BIT(2)

enum nl80211_tid_config_attr {
    NL80211_TID_CONFIG_ATTR_UNSPEC,
    NL80211_TID_CONFIG_ATTR_POLICY,
    NL80211_TID_CONFIG_ATTR_AMPDU_CTRL,
    NL80211_TID_CONFIG_ATTR_AMSDU_CTRL,
    NL80211_TID_CONFIG_ATTR_NOACK,
    NL80211_TID_CONFIG_ATTR_RETRY_SHORT,
    NL80211_TID_CONFIG_ATTR_RETRY_LONG,
    NL80211_TID_CONFIG_ATTR_MAX,
};

enum nl80211_tid_config {
    NL80211_TID_CONFIG_DISABLE = 0,
    NL80211_TID_CONFIG_ENABLE,
};

struct ieee80211_trigger {
    u8 ta[ETH_ALEN];
    u64 common_info;
    u8 variable[];
};

struct cfg80211_tid_cfg {
    u8 tids;
    u32 mask;
    u8 ampdu;
    u8 amsdu;
    u16 noack;
    u8 retry_short;
    u8 retry_long;
};

struct cfg80211_tid_config {
    u8 n_tid_conf;
    struct cfg80211_tid_cfg tid_conf[];
};
#define IEEE80211_CHAN_NO_IR        BIT(0)
#define IEEE80211_CHAN_RADAR        BIT(1)
#define IEEE80211_CHAN_NO_HT40MINUS BIT(2)
#define IEEE80211_CHAN_NO_HT40PLUS  BIT(3)
#define IEEE80211_CHAN_DISABLED     BIT(4)
#define IEEE80211_CHAN_PASSIVE_SCAN BIT(5)
#define IEEE80211_CHAN_NO_OFDM      BIT(6)
#define IEEE80211_CHAN_NO_80MHZ     BIT(7)
#define IEEE80211_CHAN_NO_160MHZ    BIT(8)

#define NL80211_SCAN_FLAG_RANDOM_ADDR BIT(0)
#define NL80211_SCAN_FLAG_RANDOM_SN   BIT(1)

#define IEEE80211_VHT_CAP_RXLDPC                                      BIT(0)
#define IEEE80211_VHT_CAP_RXSTBC_MASK                                 GENMASK(1, 0)
#define IEEE80211_VHT_CAP_SOUNDING_DIMENSIONS_MASK                    GENMASK(2, 0)
#define IEEE80211_HE_PHY_CAP1_LDPC_CODING_IN_PAYLOAD                  BIT(0)
#define IEEE80211_HE_PHY_CAP2_STBC_RX_UNDER_80MHZ                     BIT(0)
#define IEEE80211_HE_PHY_CAP5_BEAMFORMEE_NUM_SND_DIM_UNDER_80MHZ_MASK GENMASK(2, 0)

#define WLAN_EID_EXT_CAPABILITY                             127
#define WLAN_EXT_CAPA10_OBSS_NARROW_BW_RU_TOLERANCE_SUPPORT BIT(0)

#define IEEE80211_HE_PHY_CAP6_PPE_THRESHOLD_PRESENT    BIT(2)
#define IEEE80211_HE_PHY_CAP9_NOMINAL_PKT_PADDING_MASK GENMASK(2, 1)
#define IEEE80211_PPE_THRES_RU_INDEX_BITMASK_MASK      GENMASK(6, 0)
#define IEEE80211_PPE_THRES_INFO_PPET_SIZE             3
#define IEEE80211_PPE_THRES_NSS_MASK                   GENMASK(10, 8)

enum nl80211_iftype {
    NL80211_IFTYPE_UNSPECIFIED,
    NL80211_IFTYPE_ADHOC,
    NL80211_IFTYPE_STATION,
    NL80211_IFTYPE_AP,
    NL80211_IFTYPE_AP_VLAN,
    NL80211_IFTYPE_WDS,
    NL80211_IFTYPE_MONITOR,
    NL80211_IFTYPE_MESH_POINT,
    NL80211_IFTYPE_P2P_CLIENT,
    NL80211_IFTYPE_P2P_GO,
    NL80211_IFTYPE_P2P_DEVICE,
    NUM_NL80211_IFTYPES,
};
#define IEEE80211_TX_CTL_NO_ACK             BIT(0)
#define IEEE80211_TX_CTL_NO_CCK_RATE        BIT(1)
#define IEEE80211_TX_CTL_AMPDU              BIT(2)
#define IEEE80211_TX_STAT_ACK               BIT(3)
#define IEEE80211_TX_STAT_NOACK_TRANSMITTED BIT(4)
#define IEEE80211_TX_STAT_AMPDU             BIT(5)
#define IEEE80211_TX_CTL_ASSIGN_SEQ         BIT(6)
#define IEEE80211_TX_CTL_FIRST_FRAGMENT     BIT(7)
#define IEEE80211_TX_CTL_SEND_AFTER_DTIM    BIT(8)
#define IEEE80211_TX_CTL_INJECTED           BIT(9)
#define IEEE80211_TX_CTL_TX_OFFCHAN         BIT(10)
#define IEEE80211_TX_CTL_REQ_TX_STATUS      BIT(11)
#define IEEE80211_P2P_OPPPS_ENABLE_BIT      BIT(7)
#define IEEE80211_P2P_OPPPS_CTWINDOW_MASK   GENMASK(6, 0)

enum nl80211_band {
    NL80211_BAND_2GHZ = 0,
    NL80211_BAND_5GHZ,
    NL80211_BAND_6GHZ,
    NUM_NL80211_BANDS,
};

enum ieee80211_ac_numbers {
    IEEE80211_AC_VO = 0,
    IEEE80211_AC_VI,
    IEEE80211_AC_BE,
    IEEE80211_AC_BK,
};

enum nl80211_chan_width {
    NL80211_CHAN_WIDTH_20_NOHT,
    NL80211_CHAN_WIDTH_20,
    NL80211_CHAN_WIDTH_40,
    NL80211_CHAN_WIDTH_80,
    NL80211_CHAN_WIDTH_80P80,
    NL80211_CHAN_WIDTH_160,
    NL80211_CHAN_WIDTH_5,
    NL80211_CHAN_WIDTH_10,
};

struct cfg80211_chan_def {
    struct ieee80211_channel *chan;
    enum nl80211_chan_width width;
    u32 center_freq1;
    u32 center_freq2;
};

enum ieee80211_bss_type {
    IEEE80211_BSS_TYPE_ESS,
    IEEE80211_BSS_TYPE_PBSS,
    IEEE80211_BSS_TYPE_IBSS,
    IEEE80211_BSS_TYPE_MBSS,
    IEEE80211_BSS_TYPE_ANY,
};

struct cfg80211_bitrate_mask {
    struct {
        u32 control[2];
        u32 legacy;
        u8 ht_mcs[2];
        u16 vht_mcs[2];
        u16 he_mcs[2];
        u8 he_gi;
        u8 he_ltf;
    } control[NUM_NL80211_BANDS];
};

enum rate_info_bw {
    RATE_INFO_BW_20 = 0,
    RATE_INFO_BW_40,
    RATE_INFO_BW_80,
    RATE_INFO_BW_160,
    RATE_INFO_BW_HE_RU,
};

struct rate_info {
    u8 flags;
    u8 mcs;
    u8 nss;
    u16 legacy;
    u8 bw;
    u8 he_gi;
    u8 he_ltf;
    u8 he_dcm;
    u8 he_ru_alloc;
    u8 nss_ratio_enabled;
    u8 nss_ratio_info;
};

struct ieee80211_channel {
    int center_freq;
    u16 hw_value;
    u8 band;
    u32 flags;
    int max_antenna_gain;
    int max_power;
    int max_reg_power;
    bool beacon_found;
    u32 orig_flags;
    int orig_mag, orig_mpwr;
};

struct ieee80211_rate {
    u32 flags;
    u16 bitrate;
    u16 hw_value, hw_value_short;
};

struct ieee80211_sta_ht_cap {
    u16 cap;
    bool ht_supported;
    u8 ampdu_factor;
    u8 ampdu_density;
    struct {
        u8 rx_mask[10];
        u8 tx_params;
        u16 rx_highest;
        u16 tx_highest;
    } mcs;
};

struct ieee80211_sta_vht_cap {
    bool vht_supported;
    u32 cap;
    struct {
        u16 rx_mcs_map;
        u16 tx_mcs_map;
        u16 rx_highest;
        u16 tx_highest;
    } vht_mcs;
};

struct ieee80211_he_cap_elem {
    u8 mac_cap_info[6];
    u8 phy_cap_info[11];
};

struct ieee80211_he_mcs_nss_supp {
    u16 rx_mcs_80;
    u16 tx_mcs_80;
    u16 rx_mcs_80p80;
    u16 tx_mcs_80p80;
    u16 rx_mcs_160;
    u16 tx_mcs_160;
};

struct ieee80211_sta_he_cap {
    bool has_he;
    struct ieee80211_he_cap_elem he_cap_elem;
    struct ieee80211_he_mcs_nss_supp he_mcs_nss_supp;
    u8 ppe_thres[8];
};

struct ieee80211_p2p_noa_desc {
    u8 count;
    u8 type;
    u8 duration;
    u32 interval;
    u32 start_time;
};

struct ieee80211_p2p_noa_attr {
    u8 index;
    u16 oppps_ctwindow;
    struct ieee80211_p2p_noa_desc desc[2];
};

/* HE/VHT 能力位：编译期占位，值不需要和真实 mac80211 一致 */
#define IEEE80211_VHT_CAP_SU_BEAMFORMER_CAPABLE BIT(3)
#define IEEE80211_VHT_CAP_MU_BEAMFORMER_CAPABLE BIT(11)
#define IEEE80211_HE_PHY_CAP3_SU_BEAMFORMER     BIT(1)
#define IEEE80211_HE_PHY_CAP4_MU_BEAMFORMER     BIT(1)

struct ieee80211_conf {
    u32 flags;
    int power_level;
    u16 listen_interval;
};

#define IEEE80211_CONF_MONITOR BIT(0)
#define IEEE80211_CONF_PS      BIT(1)

struct ieee80211_sband_iftype_data {
    u16 types_mask;
    struct ieee80211_sta_he_cap he_cap;
    struct {
        u16 capa;
    } he_6ghz_capa;
};

struct ieee80211_supported_band {
    struct ieee80211_channel *channels;
    struct ieee80211_rate *bitrates;
    enum nl80211_band band;
    int n_channels;
    int n_bitrates;
    struct ieee80211_sta_ht_cap ht_cap;
    struct ieee80211_sta_vht_cap vht_cap;
    bool nss_ratio_enabled;
    struct ieee80211_sband_iftype_data *iftype_data;
    u32 n_iftype_data;
};

struct ieee80211_ampdu_params {
    u32 action;
    u16 tid;
    u16 ssn;
    u16 buf_size;
    struct ieee80211_sta *sta;
    u8 ampdu_factor;
    u8 ampdu_density;
};

struct ieee80211_tx_queue_params {
    u16 txop;
    u16 cw_min;
    u16 cw_max;
    u8 aifs;
    bool acm;
};

struct ieee80211_bss_conf {
    u8 bssid[ETH_ALEN];
    bool enable_beacon;
    u8 dtim_period;
    bool he_support;
    bool vht_supported;
    bool ht_supported;
    u16 beacon_int;
    u16 assoc_capability;
    struct ieee80211_p2p_noa_attr p2p_noa_attr;
    struct cfg80211_chan_def chandef;
    u32 basic_rates;
    bool nontransmitted;
    struct {
        /* mac.c 把 membership 当 2 个 __le32、position 当 4 个 __le32 读写。
           长度取上游的值：WLAN_MEMBERSHIP_LEN=8、WLAN_USER_POSITION_LEN=16。
           写成单个 u8 会让 `(__le32 *)membership` 变成“整数转指针”。 */
        u8 membership[8];
        u8 position[16];
    } mu_group;
    struct {
        u8 color;
        bool disabled;
    } he_bss_color;
};

struct cfg80211_bss_ies {
    const u8 *data;
    size_t len;
};

struct element {
    u8 id;
    u8 datalen;
    u8 data[];
};

struct cfg80211_bss {
    struct cfg80211_bss_ies *ies;
    size_t ies_len;
    struct ieee80211_channel *channel;
    u16 capability;
    int signal;
};

struct ieee80211_txq {
    u8 tid;
    u16 ac;
    void *sta;
    void *vif;
    u8 drv_priv[];
};

struct ieee80211_tx_control {
    struct ieee80211_sta *sta;
    void *vif;
    void *hw_key;
    u32 flags;
};

#define IEEE80211_SKB_RXCB(skb)  ((struct ieee80211_rx_status *)((skb)->cb))
#define SET_IEEE80211_DEV(hw, d) ((hw)->dev = (d))
#define SET_IEEE80211_PERM_ADDR(hw, a) \
    do { \
    } while (0)
#define wiphy_ext_feature_set(w, f) \
    do { \
    } while (0)

#define IEEE80211_SKB_CB(skb) ((struct ieee80211_tx_info *)((skb)->cb))

struct ieee80211_tx_info {
    u32 flags;
    u8 band;
    u8 hw_queue;
    u8 ac;
    struct ieee80211_tx_control control;
    struct {
        struct ieee80211_tx_control control;
        void *status_driver_data[2];
    } status;
    union {
        struct {
            u8 *head;
            u8 *tail;
            u8 *end;
        } raw;
        struct {
            u8 *hdr;
        } control;
    } u;
};

struct ieee80211_rx_status {
    u64 mactime;
    u8 rate_idx;
    u8 encoding;
    u8 bw;
    u8 nss;
    u8 he_gi;
    u8 enc_flags;
    u32 device_timestamp;
    u32 flag;
    u32 freq;
    u8 band;
    u8 freq_offset;
    u8 flag2;
    s8 signal;
    u8 chains;
    s8 chain_signal[IEEE80211_MAX_CHAINS];
    u8 ampdu_delimiter_crc;
    u8 zero_length_psdu_type;
};

struct ieee80211_key_conf {
    s8 keyidx;
    u8 keylen;
    u32 cipher; /* Linux 里是 u32；用 u8 会让 WLAN_CIPHER_SUITE_CCMP 永远不匹配 */
    u16 flags;
    u8 hw_key_idx;
    /* 上游是 atomic64_t；core.c 调 atomic64_inc_return(&key->tx_pn)，
       这里写成 u64 会得到 -Wincompatible-pointer-types（且参数指针类型错）。 */
    atomic64_t tx_pn;
    u8 key[32];
};

struct ieee80211_chanctx_conf {
    /* 上游是内嵌的 struct cfg80211_chan_def（不是 channel 指针）：
       chan.c 会把 &ctx->def 传给 rtw89_config_entity_chandef()，那里按
       const struct cfg80211_chan_def * 解引用。 */
    struct cfg80211_chan_def def;
    struct cfg80211_chan_def min_def;
    u8 rx_chains_static;
    u8 rx_chains_dynamic;
    u8 drv_priv[];
};

struct ieee80211_vif {
    u8 addr[ETH_ALEN];
    u8 type;
    bool p2p;
    bool csa_active;
    bool mu_mimo_owner;
    s8 bss_conf_changed;
    struct ieee80211_bss_conf bss_conf;
    struct ieee80211_chanctx_conf *chanctx_conf;
    struct {
        bool assoc;
        bool authorizing;
        u16 aid;
    } cfg;
    u8 drv_priv[];
};

struct ieee80211_link_sta {
    struct ieee80211_sta_ht_cap ht_cap;
    struct ieee80211_sta_vht_cap vht_cap;
    struct ieee80211_sta_he_cap he_cap;
    u8 rx_nss;
    u16 bandwidth;
    u32 supp_rates[NUM_NL80211_BANDS];
    struct {
        u16 max_len;
        u8 density;
        u16 max_rc_amsdu_len;
    } agg;
};

struct ieee80211_sta {
    u8 addr[ETH_ALEN];
    u16 aid;
    bool wme;
    bool tdls;
    u8 uapsd_queues;
    u8 max_sp;
    struct ieee80211_sta_ht_cap ht_cap;
    struct ieee80211_sta_vht_cap vht_cap;
    struct ieee80211_sta_he_cap he_cap;
    struct ieee80211_txq *txq[IEEE80211_NUM_TIDS];
    u8 max_amsdu_subframes;
    struct ieee80211_link_sta deflink;
    u8 drv_priv[];
};

struct wiphy {
    int dummy;
    u32 features;
    u32 interface_modes;
    u32 max_scan_ssids;
    u32 max_scan_ie_len;
    u32 available_antennas_tx;
    u32 available_antennas_rx;
    /* 上游是 const struct cfg80211_sar_capa *；rtw89_sar_capa 本身是
       const，赋给 void * 会丢掉 const（-Wdiscarded-qualifiers）。 */
    const void *sar_capa;
    void *reg_notifier;
    u32 rts_threshold;
    u32 frag_threshold;
    u32 flags;
    struct ieee80211_supported_band *bands[NUM_NL80211_BANDS];
    struct {
        u32 vif;
        u32 peer;
    } tid_config_support;
};

struct ieee80211_hw {
    struct device *dev;
    struct wiphy *wiphy;
    struct ieee80211_ops *ops;
    void *priv;
    struct ieee80211_conf conf;
    struct ieee80211_channel *channels;
    struct ieee80211_supported_band *bands[NUM_NL80211_BANDS];
    u32 flags;
    u8 max_rate_tries;
    u8 queues;
    u16 vif_data_size;
    u16 sta_data_size;
    u16 txq_data_size;
    u16 chanctx_data_size;
    u16 extra_tx_headroom;
    u8 max_rx_aggregation_subframes;
    u8 max_tx_aggregation_subframes;
    u8 uapsd_max_sp_len;
};

struct ieee80211_hw *ieee80211_alloc_hw(size_t priv_data_len, const struct ieee80211_ops *ops);
void ieee80211_free_hw(struct ieee80211_hw *hw);
void ieee80211_rx_napi(struct ieee80211_hw *hw, struct ieee80211_sta *sta, struct sk_buff *skb,
                       struct napi_struct *napi);

struct ieee80211_ops {
    int dummy;
    void (*hw_scan)(struct ieee80211_hw *hw, struct ieee80211_vif *vif, struct ieee80211_scan_request *req);
    void (*unassign_vif_chanctx)(struct ieee80211_hw *hw, struct ieee80211_vif *vif, void *ctx);
    int (*add_chanctx)(struct ieee80211_hw *hw, void *ctx);
    void (*remove_chanctx)(struct ieee80211_hw *hw, void *ctx);
    void (*change_chanctx)(struct ieee80211_hw *hw, void *ctx, u32 changed);
    int (*assign_vif_chanctx)(struct ieee80211_hw *hw, struct ieee80211_vif *vif, void *ctx);
};

struct ieee80211_scan_ies {
    const u8 *ies[NUM_NL80211_BANDS];
    size_t len[NUM_NL80211_BANDS];
    const u8 *common_ies;
    size_t common_ie_len;
};

struct cfg80211_ssid {
    u8 ssid_len;
    u8 ssid[IEEE80211_MAX_SSID_LEN];
};

struct cfg80211_scan_request {
    u32 n_ssids;
    u32 n_channels;
    u32 flags;
    bool duration_mandatory;
    u32 duration;
    const u8 *mac_addr;
    const u8 *mac_addr_mask;
    struct ieee80211_channel **channels;
    struct cfg80211_ssid *ssids;
    const u8 *ie;
    size_t ie_len;
};

struct cfg80211_scan_info {
    bool aborted;
    u64 scan_start_tsf;
    u8 tsf_bssid[ETH_ALEN];
};

struct ieee80211_scan_request {
    struct cfg80211_scan_request req;
    /* 上游是内嵌值：fw.c 里 `rtwvif->scan_ies = &scan_req->ies;` 的左侧
       是 struct ieee80211_scan_ies *，写成指针会多一层（**）。 */
    struct ieee80211_scan_ies ies;
};

struct ieee80211_radiotap_he {
    u16 data1;
    u16 data2;
    u16 data3;
    u16 data4;
    u16 data5;
    u16 data6;
};

#endif

/* ── mac80211/802.11 常量（编译占位；值只在非 FWDL 路径用到）── */
#define IEEE80211_FCTL_ORDER                          BIT(15)
#define IEEE80211_QOS_CTL_LEN                         2
#define IEEE80211_QOS_CTL_EOSP                        BIT(4)
#define IEEE80211_SCTL_SEQ                            GENMASK(15, 4)
#define IEEE80211_TX_CTRL_PORT_CTRL_PROTO             BIT(20)
#define IEEE80211_IFACE_ITER_NORMAL                   0
#define IEEE80211_TRIGGER_TYPE_BASIC                  0
#define IEEE80211_RADIOTAP_HE_DATA1_DATA_MCS_KNOWN    BIT(5)
#define IEEE80211_RADIOTAP_HE_DATA1_BW_RU_ALLOC_KNOWN BIT(6)
#define IEEE80211_RADIOTAP_HE_DATA2_GI_KNOWN          BIT(1)
#define RX_FLAG_RADIOTAP_HE                           BIT(0)
#define RX_FLAG_FAILED_FCS_CRC                        BIT(1)
#define RX_FLAG_DECRYPTED                             BIT(2)
#define RX_FLAG_MACTIME_START                         BIT(3)
#define RX_ENC_FLAG_SHORT_GI                          BIT(0)
#define NAPI_STATE_SCHED                              BIT(0)
#define BITS_PER_BYTE                                 8
#define ETH_P_ARP                                     0x0806
#define ETH_P_IP                                      0x0800
#define ETH_P_PAE                                     0x888e
#define IPPROTO_ICMP                                  1
#define IPPROTO_UDP                                   17
#define NL80211_CHAN_NO_HT                            0
#define NL80211_RATE_INFO_HE_GI_0_8                   0
#define NL80211_RATE_INFO_HE_GI_1_6                   1
#define NL80211_RATE_INFO_HE_GI_3_2                   2

#define IEEE80211_HT_CAP_LDPC_CODING     BIT(0)
#define IEEE80211_HT_CAP_SUP_WIDTH_20_40 BIT(1)
#define IEEE80211_HT_CAP_SGI_20          BIT(5)
#define IEEE80211_HT_CAP_SGI_40          BIT(6)
#define IEEE80211_HT_CAP_TX_STBC         BIT(7)
#define IEEE80211_HT_CAP_RX_STBC_SHIFT   8
#define IEEE80211_HT_CAP_DSSSCCK40       BIT(9)
#define IEEE80211_HT_CAP_MAX_AMSDU       BIT(11)
#define IEEE80211_HT_MCS_TX_DEFINED      BIT(0)
#define IEEE80211_HT_MAX_AMPDU_64K       0
#define IEEE80211_HT_MPDU_DENSITY_NONE   0

#define IEEE80211_VHT_MCS_SUPPORT_0_9                     0
#define IEEE80211_VHT_MCS_NOT_SUPPORTED                   3
#define IEEE80211_VHT_CAP_SHORT_GI_80                     BIT(5)
#define IEEE80211_VHT_CAP_SHORT_GI_160                    BIT(6)
#define IEEE80211_VHT_CAP_TXSTBC                          BIT(7)
#define IEEE80211_VHT_CAP_RXSTBC_1                        BIT(8)
#define IEEE80211_VHT_CAP_SU_BEAMFORMEE_CAPABLE           BIT(9)
#define IEEE80211_VHT_CAP_BEAMFORMEE_STS_SHIFT            10
#define IEEE80211_VHT_CAP_HTC_VHT                         BIT(13)
#define IEEE80211_VHT_CAP_MU_BEAMFORMEE_CAPABLE           BIT(14)
#define IEEE80211_VHT_CAP_MAX_A_MPDU_LENGTH_EXPONENT_MASK GENMASK(27, 25)
#define IEEE80211_VHT_CAP_SUPP_CHAN_WIDTH_160MHZ          BIT(31)

#define IEEE80211_HE_MCS_SUPPORT_0_11                              0
#define IEEE80211_HE_MCS_NOT_SUPPORTED                             3
#define IEEE80211_HE_MAC_CAP0_HTC_HE                               BIT(0)
#define IEEE80211_HE_MAC_CAP1_TF_MAC_PAD_DUR_16US                  BIT(2)
#define IEEE80211_HE_MAC_CAP2_ALL_ACK                              BIT(1)
#define IEEE80211_HE_MAC_CAP2_BSR                                  BIT(2)
#define IEEE80211_HE_MAC_CAP3_MAX_AMPDU_LEN_EXP_EXT_2              BIT(1)
#define IEEE80211_HE_MAC_CAP3_OMI_CONTROL                          BIT(3)
#define IEEE80211_HE_MAC_CAP4_OPS                                  BIT(0)
#define IEEE80211_HE_MAC_CAP4_AMSDU_IN_AMPDU                       BIT(1)
#define IEEE80211_HE_MAC_CAP5_HT_VHT_TRIG_FRAME_RX                 BIT(0)
#define IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_40MHZ_IN_2G        BIT(1)
#define IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_40MHZ_80MHZ_IN_5G  BIT(2)
#define IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_160MHZ_IN_5G       BIT(3)
#define IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_80PLUS80_MHZ_IN_5G BIT(4)
#define IEEE80211_HT_CAP_RX_STBC                                   BIT(8)
#define IEEE80211_RC_BW_CHANGED                                    BIT(0)
#define IEEE80211_RC_NSS_CHANGED                                   BIT(1)
#define IEEE80211_RC_SUPP_RATES_CHANGED                            BIT(2)
#define RATE_INFO_FLAGS_MCS                                        BIT(0)
#define RATE_INFO_FLAGS_VHT_MCS                                    BIT(1)
#define RATE_INFO_FLAGS_SHORT_GI                                   BIT(2)
#define RATE_INFO_FLAGS_HE_MCS                                     BIT(3)
#define IEEE80211_KEY_FLAG_PAIRWISE                                BIT(0)
#define IEEE80211_KEY_FLAG_GENERATE_IV                             BIT(1)
#define IEEE80211_KEY_FLAG_SW_MGMT_TX                              BIT(2)
#define IEEE80211_CHANCTX_CHANGE_WIDTH                             BIT(0)
#define IEEE80211_STA_RX_BW_20                                     0
#define IEEE80211_STA_RX_BW_40                                     1
#define IEEE80211_STA_RX_BW_80                                     2
#define IEEE80211_STA_RX_BW_160                                    3

struct ieee80211_mgmt {
    u16 frame_control;
    u16 duration;
    u8 da[ETH_ALEN];
    u8 sa[ETH_ALEN];
    u8 bssid[ETH_ALEN];
    u16 seq_ctrl;
    union {
        struct {
            u16 capab_info;
            u16 listen_interval;
            u8 variable[];
        } PACKED assoc_req;
        struct {
            u16 capab_info;
            u16 status_code;
            u16 aid;
            u8 variable[];
        } PACKED assoc_resp;
        struct {
            u16 capab_info;
            u16 listen_interval;
            u8 variable[];
        } PACKED reassoc_req;
        struct {
            u16 auth_alg;
            u16 auth_transaction;
            u16 status_code;
            u8 variable[];
        } PACKED auth;
        struct {
            u16 reason_code;
        } PACKED deauth;
        struct {
            u16 capab_info;
        } PACKED beacon;
    } u;
} PACKED;

struct ieee80211_hdr;
#define IEEE80211_HE_6GHZ_CAP_MIN_MPDU_START                            0
#define IEEE80211_HE_6GHZ_CAP_MAX_MPDU_LEN                              1
#define IEEE80211_HE_6GHZ_CAP_MAX_AMPDU_LEN_EXP                         2
#define IEEE80211_HE_PHY_CAP1_DEVICE_CLASS_A                            BIT(4)
#define IEEE80211_HE_PHY_CAP1_HE_LTF_AND_GI_FOR_HE_PPDUS_0_8US          BIT(5)
#define IEEE80211_HE_PHY_CAP2_DOPPLER_TX                                BIT(2)
#define IEEE80211_HE_PHY_CAP2_NDP_4x_LTF_AND_3_2US                      BIT(3)
#define IEEE80211_HE_PHY_CAP2_STBC_TX_UNDER_80MHZ                       BIT(4)
#define IEEE80211_HE_PHY_CAP3_DCM_MAX_CONST_TX_16_QAM                   BIT(4)
#define IEEE80211_HE_PHY_CAP3_DCM_MAX_CONST_RX_16_QAM                   BIT(5)
#define IEEE80211_HE_PHY_CAP3_DCM_MAX_TX_NSS_2                          BIT(6)
#define IEEE80211_HE_PHY_CAP3_RX_PARTIAL_BW_SU_IN_20MHZ_MU              BIT(7)
#define IEEE80211_HE_PHY_CAP4_SU_BEAMFORMEE                             BIT(2)
#define IEEE80211_HE_PHY_CAP4_BEAMFORMEE_MAX_STS_UNDER_80MHZ_4          BIT(3)
#define IEEE80211_HE_PHY_CAP4_BEAMFORMEE_MAX_STS_ABOVE_80MHZ_4          BIT(4)
#define IEEE80211_HE_PHY_CAP5_NG16_SU_FEEDBACK                          BIT(3)
#define IEEE80211_HE_PHY_CAP5_NG16_MU_FEEDBACK                          BIT(4)
#define IEEE80211_HE_PHY_CAP6_CODEBOOK_SIZE_42_SU                       BIT(3)
#define IEEE80211_HE_PHY_CAP6_CODEBOOK_SIZE_75_MU                       BIT(4)
#define IEEE80211_HE_PHY_CAP6_TRIG_SU_BEAMFORMING_FB                    BIT(5)
#define IEEE80211_HE_PHY_CAP6_PARTIAL_BW_EXT_RANGE                      BIT(6)
#define IEEE80211_HE_PHY_CAP7_POWER_BOOST_FACTOR_SUPP                   BIT(1)
#define IEEE80211_HE_PHY_CAP7_HE_SU_MU_PPDU_4XLTF_AND_08_US_GI          BIT(2)
#define IEEE80211_HE_PHY_CAP7_MAX_NC_1                                  BIT(3)
#define IEEE80211_HE_PHY_CAP8_HE_ER_SU_PPDU_4XLTF_AND_08_US_GI          BIT(1)
#define IEEE80211_HE_PHY_CAP8_20MHZ_IN_160MHZ_HE_PPDU                   BIT(2)
#define IEEE80211_HE_PHY_CAP8_80MHZ_IN_160MHZ_HE_PPDU                   BIT(3)
#define IEEE80211_HE_PHY_CAP8_HE_ER_SU_1XLTF_AND_08_US_GI               BIT(4)
#define IEEE80211_HE_PHY_CAP8_DCM_MAX_RU_996                            BIT(5)
#define IEEE80211_HE_PHY_CAP9_LONGER_THAN_16_SIGB_OFDM_SYM              BIT(3)
#define IEEE80211_HE_PHY_CAP9_NOMINAL_PKT_PADDING_16US                  BIT(4)
#define IEEE80211_HE_PHY_CAP9_TX_1024_QAM_LESS_THAN_242_TONE_RU         BIT(5)
#define IEEE80211_HE_PHY_CAP9_RX_1024_QAM_LESS_THAN_242_TONE_RU         BIT(6)
#define IEEE80211_HE_PHY_CAP9_RX_FULL_BW_SU_USING_MU_WITH_COMP_SIGB     BIT(7)
#define IEEE80211_HE_PHY_CAP9_RX_FULL_BW_SU_USING_MU_WITH_NON_COMP_SIGB BIT(8)
#define IEEE80211_VHT_MAX_AMPDU_1024K                                   0
#define IEEE80211_WMM_IE_STA_QOSINFO_SP_ALL                             0
#define NL80211_EXT_FEATURE_CAN_REPLACE_PTK0                            0
#define NL80211_FEATURE_SCAN_RANDOM_MAC_ADDR                            0

/* TX 完成回调：我们不需要 mac80211 的 status 处理，但必须释放 skb，
   否则 TXWD 回收后 skb 本身和它的 DMA 数据都会泄漏。 */
void ieee80211_tx_status_ni(struct ieee80211_hw *hw, struct sk_buff *skb);
void ieee80211_tx_info_clear_status(struct ieee80211_tx_info *info);
void ieee80211_free_txskb(struct ieee80211_hw *hw, struct sk_buff *skb);

/* ── mac80211 / cfg80211 链接占位函数的原型 ──────────────────────
   这些符号的实现在 ../mac80211/mac80211_compat.c，都是“什么都不做”的
   占位（返回 0/NULL）。原型必须写在这里：不写的话调用点按隐式 int 处理，
   返回指针的那几个（beacon/txq/probe req …）会被截断成 32 位 —— 正是
   rtw89_os.h 顶部记的那类崩溃。

   签名按上游 Linux 6.2.15 抄，只把用不到的 enum 退化成 int（我们的
   nl80211.h 只有 #define，没有对应的 enum 类型）。
   改这里的参数表必须同步改 mac80211_compat.c 里的定义，否则两个 TU 看到
   的函数类型不一致（链接器不查，运行期才炸）。
*/
struct sk_buff *ieee80211_beacon_get_tim(struct ieee80211_hw *hw, struct ieee80211_vif *vif, u16 *tim_offset,
                                         u16 *tim_length, unsigned int link_id);
struct sk_buff *ieee80211_pspoll_get(struct ieee80211_hw *hw, struct ieee80211_vif *vif);
struct sk_buff *ieee80211_proberesp_get(struct ieee80211_hw *hw, struct ieee80211_vif *vif);
struct sk_buff *ieee80211_nullfunc_get(struct ieee80211_hw *hw, struct ieee80211_vif *vif, int link_id, bool qos_ok);
struct sk_buff *ieee80211_probereq_get(struct ieee80211_hw *hw, const u8 *src_addr, const u8 *ssid, size_t ssid_len,
                                       size_t tailroom);

bool ieee80211_has_a4(__le16 fc);
unsigned int ieee80211_hdrlen(__le16 fc);
bool ieee80211_is_beacon(__le16 fc);
bool ieee80211_is_data(__le16 fc);
bool ieee80211_is_data_qos(__le16 fc);
bool ieee80211_is_mgmt(__le16 fc);
bool ieee80211_is_nullfunc(__le16 fc);
bool ieee80211_is_trigger(__le16 fc);

int ieee80211_register_hw(struct ieee80211_hw *hw);
void ieee80211_unregister_hw(struct ieee80211_hw *hw);
void ieee80211_restart_hw(struct ieee80211_hw *hw);
void ieee80211_scan_completed(struct ieee80211_hw *hw, struct cfg80211_scan_info *info);

void ieee80211_stop_queues(struct ieee80211_hw *hw);
void ieee80211_wake_queues(struct ieee80211_hw *hw);
void ieee80211_queue_work(struct ieee80211_hw *hw, struct work_struct *work);
void ieee80211_queue_delayed_work(struct ieee80211_hw *hw, struct delayed_work *dwork, unsigned long delay);

void ieee80211_iterate_active_interfaces_atomic(struct ieee80211_hw *hw, u32 iter_flags,
                                                void (*iter)(void *data, u8 *mac, struct ieee80211_vif *vif),
                                                void *data);
void ieee80211_iterate_stations_atomic(struct ieee80211_hw *hw, void (*iter)(void *data, struct ieee80211_sta *sta),
                                       void *data);
void ieee80211_iter_keys_rcu(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
                             void (*iter)(struct ieee80211_hw *hw, struct ieee80211_vif *vif, struct ieee80211_sta *sta,
                                          struct ieee80211_key_conf *key, void *data),
                             void *data);

struct ieee80211_txq *ieee80211_next_txq(struct ieee80211_hw *hw, u8 ac);
void ieee80211_return_txq(struct ieee80211_hw *hw, struct ieee80211_txq *txq, bool skip);
void ieee80211_txq_get_depth(struct ieee80211_txq *txq, unsigned long *frame_cnt, unsigned long *byte_cnt);
void ieee80211_txq_schedule_start(struct ieee80211_hw *hw, u8 ac);
void ieee80211_txq_schedule_end(struct ieee80211_hw *hw, u8 ac);
struct sk_buff *ieee80211_tx_dequeue_ni(struct ieee80211_hw *hw, struct ieee80211_txq *txq);

int ieee80211_start_tx_ba_session(struct ieee80211_sta *sta, u16 tid, u16 timeout);
int ieee80211_stop_tx_ba_session(struct ieee80211_sta *sta, u16 tid);

/* cfg80211（上游 6.2.15；enums 与我们的 #define 兼容，第三参数用 int） */
void cfg80211_bss_iter(struct wiphy *wiphy, struct cfg80211_chan_def *chandef,
                       void (*iter)(struct wiphy *wiphy, struct cfg80211_bss *bss, void *data), void *data);
u32 cfg80211_calculate_bitrate(struct rate_info *rate);
void cfg80211_chandef_create(struct cfg80211_chan_def *chandef, struct ieee80211_channel *chan, int chantype);
const struct element *cfg80211_find_elem(u8 elem_id, const u8 *ies, int ielen);

/* 真实现（不是占位）：信道号 → 中心频率，三处 vendored 调用点
   （chan.c/core.c/rtw8852b.c）都读返回值。签名按上游 6.2.15 写。 */
u32 ieee80211_channel_to_frequency(u32 chan, enum nl80211_band band);
