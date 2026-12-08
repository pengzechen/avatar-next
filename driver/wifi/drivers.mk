# SPDX-License-Identifier: MIT
#
# WiFi 驱动选择。
#
# WIFI=none（默认）时 platform.conf 里的 wifi 块不会生成设备表项，
# 其它平台完全不受影响。

WIFI ?= $(DEV_WIFI_TYPE)

ifeq ($(WIFI),rtl8852be)
    ifeq ($(ARCH),aarch64)
        DRIVER_SRCS_CFLAGS += driver/wifi/rtl8852be.c
        DRIVER_SRCS_CFLAGS += driver/wifi/rtw89_adapter/hci.c
        DRIVER_SRCS_CFLAGS += driver/wifi/rtw89_adapter/linux_compat.c
        DRIVER_SRCS_CFLAGS += driver/wifi/rtw89_adapter/compat_pci.c
        DRIVER_SRCS_CFLAGS += driver/wifi/rtw89_adapter/compat_dma.c
        DRIVER_SRCS_CFLAGS += driver/wifi/rtw89_adapter/compat_skb.c
        DRIVER_SRCS_CFLAGS += driver/wifi/mac80211/mac80211_compat.c
        DRIVER_SRCS_CFLAGS += driver/wifi/mac80211/mac80211_rx.c
        DRIVER_SRCS_CFLAGS += driver/wifi/mac80211/mac80211_tx.c
        DRIVER_SRCS_CFLAGS += driver/wifi/rtw8852be_info.c
        DRIVER_SRCS_CFLAGS += driver/wifi/probe.c
        DRIVER_SRCS_CFLAGS += driver/wifi/station/station.c
        DRIVER_SRCS_CFLAGS += driver/wifi/station/frame.c
        DRIVER_SRCS_CFLAGS += driver/wifi/station/config.c
        DRIVER_SRCS_CFLAGS += driver/wifi/station/scan.c
        DRIVER_SRCS_CFLAGS += driver/wifi/station/join.c
        DRIVER_SRCS_CFLAGS += driver/wifi/station/eapol.c
        DRIVER_SRCS_CFLAGS += driver/wifi/station/data.c
        DRIVER_SRCS_CFLAGS += driver/wifi/security/wpa.c
        DRIVER_SRCS_CFLAGS += driver/wifi/station/stats.c

        # rtw89 8852B 硬件层（BSD-3）。regd/sar 暂不编（法规/功率特性）。
        # 上游目录里的文件保持原样，兼容层在 driver/wifi/rtw89_adapter/。
        RTW89_SRCS := cam chan coex core debug efuse fw mac pci phy ps ser \
                      rtw8852b rtw8852b_rfk rtw8852b_rfk_table rtw8852b_table
        # 单列一组（不是 DRIVER_SRCS_CFLAGS）：这些是**未修改的上游源码**，
        # 只压“上游代码风格”类警告，见 mk/build.mk 的规则注释。
        #
        # 压掉的四类都是 Linux 自己也不报的（内核用 -Wno-unused-parameter，
        # sign-compare 在 6.2 上游同样一堆）。**不要**在这里加 -w，也不要
        # 加 -Wno-implicit-function-declaration / -Wno-int-conversion：
        # 那两类在这棵树里真的抓到过 32 位指针截断（见 rtw89_os.h 顶部）。
        RTW89_VENDOR_CFLAGS := -Wno-unused-parameter -Wno-sign-compare \
                               -Wno-unused-variable -Wno-missing-field-initializers
        DRIVER_SRCS_VENDOR += $(addprefix driver/wifi/rtw89/,$(addsuffix .c,$(RTW89_SRCS)))
        CFLAGS             += -DDRIVER_WIFI_RTL8852BE=1
        # STA 不启用 A-MPDU：RX buffer 从 11460 降到 4096，
        # 否则 256×2 个 RX skb 会占掉 8 MB 恒等 DMA 区的大部分。
        CFLAGS             += -DRTW89_PCI_RX_BUF_SIZE=4096
        CFLAGS             += -DDRIVER_WIFI_RTW89_ADAPTER=1
        CFLAGS             += -Idriver/wifi -Idriver/wifi/rtw89_adapter/include -Idriver/wifi/rtw89
    else
        $(error WIFI=rtl8852be is only supported on ARCH=aarch64)
    endif
else ifeq ($(WIFI),none)
else ifeq ($(WIFI),)
else
    $(error Invalid WIFI. Use: none, rtl8852be)
endif
