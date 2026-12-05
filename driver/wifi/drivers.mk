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
        DRIVER_SRCS_CFLAGS += driver/wifi/rtw89_port/rt.c
        CFLAGS             += -DDRIVER_WIFI_RTL8852BE=1
        CFLAGS             += -DDRIVER_WIFI_RTW89_PORT=1
        CFLAGS             += -Idriver/wifi/rtw89_port/include -Idriver/wifi/rtw89
    else
        $(error WIFI=rtl8852be is only supported on ARCH=aarch64)
    endif
else ifeq ($(WIFI),none)
else ifeq ($(WIFI),)
else
    $(error Invalid WIFI. Use: none, rtl8852be)
endif
