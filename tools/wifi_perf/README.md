# WiFi driver performance bench

Branch: `perf/wifi`

## Tools

- `udpflood.c` — board-side UDP sender (static aarch64-musl), measures the
  TX path through lwIP + `wifi_data_path_transmit`.
- `udpsink.py` — host-side UDP sink, measures what actually arrives over the
  air (TX end-to-end).

Build the board tool:

```sh
aarch64-linux-musl-gcc -O2 -static -no-pie tools/wifi_perf/udpflood.c -o udpflood
```

Deploy: serve `udpflood` over the wired HTTP server, `wget` it to `/tmp` on
the board. Host must be on the same AP (SSID/PSK in `/boot/wifi.conf`).

## Baseline (RK3588, 2.4 GHz ch1, AP `pzcgt6`)

| Direction | Result |
|---|---|
| AP -> board (UDP 1400B, `bwtest` sink) | **1.65 MB/s, 13.7 Mbps, ~1250 pps** |
| board -> host (driver `sendto` accepted) | 4.89 MB/s, 41 Mbps, 3665 pps |
| board -> host (host actually received) | **0.72 MB/s, ~430 pps** |
| driver TX errors during flood | `ERR -28` (ENOSPC), logged per frame at WARN |

## Bottleneck

- TX rate is fixed by RSSI thresholds in `mlme_pick_data_rate()`
  (`station.c`); at -66 dBm it picks **OFDM36 (36 Mbps)**.
- Association has no HT Capabilities IE, so the link is 802.11g OFDM only.
- No A-MPDU/BA: one MPDU per TX descriptor, one ACK per frame.
- Per-frame `KLOG_WARN` on ENOSPC makes serial logging a second bottleneck.

## Experiment plan

1. Remove per-frame WARN logging; count only.
2. Force OFDM54 (or make the rate thresholds configurable) and re-measure.
3. Add HT Capabilities IE + HT MCS7 TX rate (802.11n 20 MHz) and re-measure.
4. A-MPDU/BA session (vendor H2C + aggregated TX) — the big jump.

## Forced OFDM54 (first experiment)

`mlme_pick_data_rate()` normally caps at OFDM36; forcing OFDM54:

| Metric | OFDM36 | OFDM54 forced |
|---|---|---|
| driver `sendto` accepted | 4.89 MB/s | 3.30 MB/s |
| host actually received | 0.72 MB/s | **0.80 MB/s** |
| TX errors | -ENOSPC | -ENOSPC (more) |

Only ~11% better end-to-end, and the accepted rate drops (retries fill the TX
ring). The test topology is two hops (board -> AP -> host), so this measures
the AP forwarding path as much as the driver. Need a one-hop setup (host as
AP) before drawing conclusions about the driver's TX ceiling.

## hostapd one-hop attempt (inconclusive)

Host `wlp0s20f3` as AP (hostapd 2.4 GHz ch6, WPA2-CCMP), board associated,
small ping RTT ~0.5-1.5 ms. But large frames fail:

- `ping -s 1400` host -> board: **95% loss** (1/20);
- board -> host UDP flood: **0.04 MB/s** received.

The host Intel AP link is unusable for >1 KB frames, so it cannot measure the
driver TX ceiling. Large-frame loss is on the air/AP side, not the driver
(the board accepted 1.35 MB/s of sendto).

Next options: 5 GHz hostapd, or an external AP with a wired-backhaul peer.

## hostapd 2.4 GHz ch1 + HT/WMM (also inconclusive)

With `ieee80211n=1`, `wmm_enabled=1`, channel 1:

- large ping (1400B) both directions: 20/20, 0% loss, RTT ~2 ms;
- but sustained traffic collapses: UDP ~0.04 MB/s, `wget` over HTTP stalls.

The Intel AP can do single large frames but not bursts, so it still cannot
measure the driver ceiling. External AP remains the only stable peer.

## yeteng-AAA1 (2.4 GHz ch6, 11n, signal 94) — usable environment

Board + host both as STAs on the AP (two hops), but stable and lossless:

| Direction | Result |
|---|---|
| AP -> board UDP flood | **3.5~3.7 MB/s (30 Mbps)** received; host offered ~8.5 MB/s, so `lost` is host-side overflow, not link loss |
| board -> host UDP | **0.93 MB/s** received (5567/5568, no loss); driver accepted 1.05 MB/s |
| TX pps | ~783 pps at 1400B, i.e. OFDM36 ACK/backoff limited |

Much better than `pzcgt6`: no large-frame loss, stable RTT. Still two hops, so
absolute TX includes AP forwarding, but it is good for A/B experiments
(rate/HT changes) because the link is clean. RX is not capped by the board's
OFDM36 TX limit (that cap only affects board TX).

## ADDBA handshake (done)

After the 4-way handshake the station sends an ADDBA Request (TID0, buffer
64, immediate BA, SSN = current seq). The AP accepts:

```text
[mlme] ADDBA response: status=0
[mlme] ADDBA: established=1
start: rc=0 ... ht=1 ba=1 rate=0x87
```

`/proc/wifi` now reports `ht=` and `ba=`. A-MPDU TX aggregation itself is the
next step; current TX is still one MPDU per descriptor (~1 MB/s).

## A-MPDU TX (N=4) + BA CAM — first real gain

With ADDBA established and BA CAM programmed (`h2c=0 ssn=6`), TX now batches
4 Ethernet frames per A-MPDU (`agg_en`, `ampdu_num=3`):

| TX path | host received |
|---|---|
| single MPDU (before) | 0.93 MB/s (5598 pkts / 8s) |
| A-MPDU N=4 | **3.17 MB/s (18986 pkts / 8s), ~3.4x** |

Caveat: `wifi_data_path_transmit` currently returns success even when the
queue flush hits `-ENOSPC`, so `udpflood` reports a bogus 103 MB/s; the real
air rate is the host RX number. Backpressure (return `-ENOSPC` to lwIP) is
the next fix. RX is unchanged (~3.6 MB/s); the AP already sends 11g/54M.

## A-MPDU N sweep and backpressure attempt

| N | host RX |
|---|---|
| 4 | 3.17 ~ 3.81 MB/s |
| 8 | 4.47 MB/s |
| **16** | **4.59 ~ 4.76 MB/s** |
| 32 | 4.56 MB/s |

N=16 is the sweet spot. A naive backpressure (return `-ENOSPC` when the
flush fails) collapsed throughput to **1.00 MB/s**: partial batches and
missing BA/TX-completion handling make the driver stop draining. Reverted.
Proper flow control needs BA-aware TX completion, not just an error return.

## Token bucket + TCP reality check

A 6 MB/s TX token bucket (32 KB burst) lifted UDP host RX slightly to
**4.97 MB/s**, but the board's `sendto` still reports ~104 MB/s: lwIP's
`udp_sendto()` does not propagate `linkoutput` errors, so the app cannot see
the drop. Real TCP is much slower:

- 1.4 MB wget: 2.38 s -> **0.60 MB/s**
- 8 MB wget: still ~7.6 MB after 24 s -> **~0.32 MB/s**

TCP is losing to queue drops/retransmits; A-MPDU alone does not fix TCP flow
control. Next: throttle before lwIP queues (socket/netif credit) or block the
producer briefly, and make TX completion BA-aware.

## Socket-layer TX credit (honest numbers)

`wifi_tx_try_reserve()` (6 MB/s token bucket) is now checked in the UDP
`sendto` path before lwIP queues the packet; exhausted credit returns
`-105` (ENOBUFS).

| Metric | Board `sendto` | Host RX |
|---|---|---|
| before credit | 103 MB/s (fake) | 4.5 MB/s |
| **with credit** | **5.96 MB/s (35328 pkts/7.9s)** | **4.51 MB/s** |

TCP is a different story: `wget` downloads data **host -> board** (RX path,
board only sends ACKs), so A-MPDU TX does not help it:

- 1.4 MB: 4.33 s -> **0.33 MB/s**
- 8 MB: ~6.8 MB in 20 s -> **~0.34 MB/s**

Need a TCP upload test (board as sender) and/or RX/TCP tuning to evaluate the
TX path under TCP.

## TCP download fix: keep small frames out of A-MPDU

TCP ACKs were being batched into A-MPDU together with data frames, adding
2 ms queue latency and bad small-frame aggregation. Sending frames < 128 B
directly (no queue, no agg) fixed TCP:

| TCP download | before | after |
|---|---|---|
| 1.4 MB | 4.46 s (0.32 MB/s) | **0.84 s (1.7 MB/s)** |
| 8 MB | ~0.34 MB/s | **4.37 s (1.87 MB/s)** |

Also added handling for AP-initiated ADDBA Request (respond + RX BA), but
yeteng-AAA1 never sends one, so RX A-MPDU is still off.

A 2SS (MCS15) attempt made association fail (M3, no DHCP), so it was reverted
to 1SS MCS7.

## 2SS RX on 2.4G yeteng

Advertise MCS8..15 in the HT MCS set while keeping TX at 1SS MCS7:

- yeteng-AAA1: M5, `ht=1 ba=1 rate=0x87` (TX MCS7);
- LAN TCP 8MB (httpget, 64KB reads): **0.96 -> 1.13 MB/s**.

TX MCS15 with 2SS previously broke the 4-way (M3); RX-only 2SS is safe.

## 2SS TX after BA (MCS15) on yeteng

Keep EAPOL/4-way at 1SS MCS7, switch to MCS15 2SS only after ADDBA:

| Test | Result |
|---|---|
| yeteng-AAA1 assoc | M5, `rate=0x8f` |
| LAN TCP 8MB (httpget 64KB) | **11.08 MB/s** (was 1.13) |
| UDP TX A-MPDU board->host | **5.48 MB/s** |

The earlier failure was using MCS15 during the 4-way; gating on `ba=1`
avoids it. Real internet single-stream is still limited by the 64 KB TCP
window at ~46 ms RTT (theoretical ~1.4 MB/s), not by the WiFi link.
