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
# 1 = 使用 IDMAC（内部 DMA）；0 = PIO。
# RK3588 @ 50 MHz 4-bit + 当前卡实测：1 MiB 顺序写 PIO 10.4 MB/s、
# IDMAC 10.1 MB/s；读 11.7 vs 11.4 MB/s。瓶颈在卡/50 MHz 总线而不是
# CPU 搬运，所以默认 PIO（更简单、少一层 cache 维护）。换 UHS 卡或
# 以后上 SDR104/DDR52 时可以打开 IDMAC 再测。
DWMMC_IDMAC ?= 0
CFLAGS += -DDWMMC_IDMAC=$(DWMMC_IDMAC)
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
    DRIVER_SRCS_BLK += driver/blk/blk_cache.c
    DRIVER_SRCS_BLK += driver/blk/emmc_sdhci.c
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
