# SPDX-License-Identifier: MIT
#
# 根块设备选择：ramblk（QEMU/RK3588 内存盘）或 sdblk（SG2002 SD 卡）。

BLOCK ?= $(DEV_BLOCK_TYPE)

# DWMMC_TEST=1：把 RK3588 的 dw_mmc 驱动以“只初始化 + 读 LBA0 自检”的方式
# 编进来，但不注册为根块设备（根仍是 ramblk/TFTP rootfs）。用来在不动 SD 卡
# 分区的前提下验证 SD 读路径；确认后再把 platform.conf 的 block.driver 改成
# dwmmc，走真正的 SD rootfs。
DWMMC_TEST ?= 0
DWMMC_TEST_WRITE ?= 0
ifeq ($(DWMMC_TEST_WRITE),1)
ifneq ($(DWMMC_TEST),1)
    $(error DWMMC_TEST_WRITE=1 requires DWMMC_TEST=1)
endif
    CFLAGS += -DDWMMC_TEST_WRITE=1
endif

ifeq ($(BLOCK),ramblk)
    DRIVER_SRCS_BLK += driver/blk/ramblk.c
else ifeq ($(BLOCK),virtio)
    DRIVER_SRCS_BLK += driver/blk/virtio_blk.c
else ifeq ($(BLOCK),sdblk)
    DRIVER_SRCS_BLK += driver/blk/sdblk.c
    CFLAGS           += -DDRIVER_SDBLK_SG2002=1
    ifneq ($(ARCH),riscv64)
        $(error BLOCK=sdblk is only valid on riscv64)
    endif
else ifeq ($(BLOCK),dwmmc)
    DRIVER_SRCS_BLK += driver/blk/dwmmc.c
    CFLAGS           += -DDWMMC_ROOT=1
    ifneq ($(ARCH),aarch64)
        $(error BLOCK=dwmmc is only valid on aarch64)
    endif
else ifneq ($(BLOCK),)
    $(error Invalid BLOCK driver: $(BLOCK). Use: ramblk, virtio, sdblk or dwmmc)
endif

# Bring-up 自检后端：与 BLOCK=ramblk 共存，只读不注册根设备。
ifeq ($(DWMMC_TEST),1)
ifneq ($(BLOCK),dwmmc)
    DRIVER_SRCS_BLK += driver/blk/dwmmc.c
    CFLAGS           += -DDWMMC_ROOT=0
endif
endif
