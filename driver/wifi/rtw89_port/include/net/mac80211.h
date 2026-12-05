/* SPDX-License-Identifier: MIT */
#ifndef RTW89_NET_MAC80211_H
#define RTW89_NET_MAC80211_H
#include "rtw89_os.h"

#define IEEE80211_NUM_TIDS 16
#define IEEE80211_NUM_ACS 4
#define IEEE80211_MAX_SSID_LEN 32
#define IEEE80211_MAX_CHAINS 4
#define IEEE80211_MAX_AMPDU_BUF 0x100
#define IEEE80211_MAX_AMPDU_BUF_HE 0x100
#define IEEE80211_MAX_AMPDU_BUF_EHT 0x100
#define IEEE80211_MAX_QUEUES 16
#define IEEE80211_MAX_DATA_LEN 2304
#define IEEE80211_CHAN_NO_IR BIT(0)
#define IEEE80211_CHAN_RADAR BIT(1)
#define IEEE80211_CHAN_NO_HT40MINUS BIT(2)
#define IEEE80211_CHAN_NO_HT40PLUS BIT(3)
#define IEEE80211_CHAN_DISABLED BIT(4)
#define IEEE80211_CHAN_PASSIVE_SCAN BIT(5)
#define IEEE80211_CHAN_NO_OFDM BIT(6)
#define IEEE80211_CHAN_NO_80MHZ BIT(7)
#define IEEE80211_CHAN_NO_160MHZ BIT(8)

#define NL80211_SCAN_FLAG_RANDOM_ADDR BIT(0)
#define NL80211_SCAN_FLAG_RANDOM_SN BIT(1)

#define IEEE80211_VHT_CAP_RXLDPC BIT(0)
#define IEEE80211_VHT_CAP_RXSTBC_MASK GENMASK(1, 0)
#define IEEE80211_VHT_CAP_SOUNDING_DIMENSIONS_MASK GENMASK(2, 0)
#define IEEE80211_HE_PHY_CAP1_LDPC_CODING_IN_PAYLOAD BIT(0)
#define IEEE80211_HE_PHY_CAP2_STBC_RX_UNDER_80MHZ BIT(0)
#define IEEE80211_HE_PHY_CAP5_BEAMFORMEE_NUM_SND_DIM_UNDER_80MHZ_MASK GENMASK(2, 0)

#define WLAN_EID_EXT_CAPABILITY 127
#define WLAN_EXT_CAPA10_OBSS_NARROW_BW_RU_TOLERANCE_SUPPORT BIT(0)

#define IEEE80211_HE_PHY_CAP6_PPE_THRESHOLD_PRESENT BIT(2)
#define IEEE80211_HE_PHY_CAP9_NOMINAL_PKT_PADDING_MASK GENMASK(2, 1)
#define IEEE80211_PPE_THRES_RU_INDEX_BITMASK_MASK GENMASK(6, 0)
#define IEEE80211_PPE_THRES_INFO_PPET_SIZE 3
#define IEEE80211_PPE_THRES_NSS_MASK GENMASK(10, 8)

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
#define IEEE80211_TX_CTL_NO_ACK BIT(0)
#define IEEE80211_TX_CTL_NO_CCK_RATE BIT(1)
#define IEEE80211_TX_CTL_AMPDU BIT(2)
#define IEEE80211_TX_STAT_ACK BIT(3)
#define IEEE80211_TX_STAT_NOACK_TRANSMITTED BIT(4)
#define IEEE80211_TX_STAT_AMPDU BIT(5)
#define IEEE80211_TX_CTL_ASSIGN_SEQ BIT(6)
#define IEEE80211_TX_CTL_FIRST_FRAGMENT BIT(7)
#define IEEE80211_TX_CTL_SEND_AFTER_DTIM BIT(8)
#define IEEE80211_TX_CTL_INJECTED BIT(9)
#define IEEE80211_TX_CTL_TX_OFFCHAN BIT(10)
#define IEEE80211_TX_CTL_REQ_TX_STATUS BIT(11)
#define IEEE80211_P2P_OPPPS_ENABLE_BIT BIT(7)
#define IEEE80211_P2P_OPPPS_CTWINDOW_MASK GENMASK(6, 0)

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
};

struct ieee80211_sta_vht_cap {
    bool vht_supported;
    u32 cap;
};

struct ieee80211_he_cap_elem {
    u8 mac_cap_info[6];
    u8 phy_cap_info[11];
};

struct ieee80211_sta_he_cap {
    bool has_he;
    struct ieee80211_he_cap_elem he_cap_elem;
    u8 he_mcs_nss_supp[16];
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
#define IEEE80211_HE_PHY_CAP3_SU_BEAMFORMER BIT(1)
#define IEEE80211_HE_PHY_CAP4_MU_BEAMFORMER BIT(1)

struct ieee80211_conf {
    u32 flags;
    int power_level;
    u16 listen_interval;
};

#define IEEE80211_CONF_MONITOR BIT(0)
#define IEEE80211_CONF_PS BIT(1)

struct ieee80211_sband_iftype_data {
    u8 data[64];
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
    struct {
        u8 membership;
        u8 position;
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
    u8 drv_priv[];
};

struct ieee80211_tx_control {
    struct ieee80211_sta *sta;
};

struct ieee80211_tx_info {
    u32 flags;
    u8 band;
    u8 hw_queue;
    u8 ac;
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
    u8 cipher;
    u16 flags;
    u8 key[32];
};

struct ieee80211_chanctx_conf {
    struct ieee80211_channel *def;
    struct ieee80211_channel *min_def;
    u8 rx_chains_static;
    u8 rx_chains_dynamic;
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
    } cfg;
    u8 drv_priv[];
};

struct ieee80211_link_sta {
    struct ieee80211_sta_ht_cap ht_cap;
    struct ieee80211_sta_vht_cap vht_cap;
    struct ieee80211_sta_he_cap he_cap;
    u8 rx_nss;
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
    struct ieee80211_link_sta deflink;
    u8 drv_priv[];
};

struct wiphy {
    int dummy;
    u32 rts_threshold;
    u32 frag_threshold;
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
};

struct ieee80211_ops {
    int dummy;
    void (*hw_scan)(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
                    struct ieee80211_scan_request *req);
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
    struct ieee80211_scan_ies *ies;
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
