# mk/config.mk — 基本参数 / 平台配置生成 / 日志标志 / 目录与默认目标
# 必须最先 include：后续片段都依赖这里生成的 platform.mk 与目录变量。

# ─── §1  基本参数 ─────────────────────────────────────────────────────────────
# 平台配置：平台唯一决定架构，正常构建只需要传 PLATFORM=<platform>。
# 兼容旧命令：如果只传 ARCH=<arch> 而不传 PLATFORM，则映射到 qemu-virt-<arch>。
ifeq ($(origin PLATFORM), undefined)
ifeq ($(origin ARCH), command line)
PLATFORM := qemu-virt-$(ARCH)
else
PLATFORM := qemu-virt-aarch64
endif
endif

# 日志级别配置
LOG ?= info

# QEMU vCPU 数量（用于 run / run-fs / test-*）
# 既传给 QEMU 的 -smp，也经 -DCONFIG_SMP_CPUS 传给内核。
# 默认 1：此时 cpu_bring_up_all() 直接返回，从核不启动，内核单核运行。
SMP ?= 1
ifeq ($(filter $(SMP),1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16),)
$(error Invalid SMP value '$(SMP)'. Use SMP=1..16)
endif

# ── ROOTFS：根文件系统存放方式 ───────────────────────────────────────────
#   ROOTFS 未指定：沿用 platform.conf 的 block.driver（现有默认，QEMU 是 ramblk）
#   ROOTFS=ramfs ：rootfs 预加载到 RAM，走 ramblk（当前默认）
#   ROOTFS=virtio：rootfs 作为 virtio-blk 磁盘，走 virtio-blk（QEMU 用 -drive）
# 两者都从同一个 ext4 镜像启动；virtio 模式对镜像的写入会持久化。
ROOTFS ?=
ifeq ($(ROOTFS),virtio)
    BLOCK := virtio
else ifeq ($(ROOTFS),ramfs)
    BLOCK := ramblk
else ifneq ($(ROOTFS),)
    $(error Invalid ROOTFS value '$(ROOTFS)'. Use: ramfs or virtio)
endif

# ── VMM：编不编虚拟化子系统（kernel/vmm/）────────────────────────────────────
#   VMM=1（默认）：编 kernel/vmm/ 全部代码 + fs/pseudofs/vmm_dev.c（/dev/vmm），
#                  rootfs 装 /bin/vmm-run 与 guest 镜像。
#   VMM=0：整段不编 —— 没有 VMM、/dev/vmm、guest 直启，rootfs 也不装
#          vmm-run / guest 镜像（省 ~20-40 MiB）。宿主的 stage-2/G-stage/EPT
#          页表代码（kernel/mm/）仍在，因为 NPU 驱动要查它；但没有任何 VM
#          会被创建。
#
# 它同时改 CFLAGS（-DCONFIG_VMM）、**源文件列表**和 rootfs 内容，所以必须进
# _CFG_SIG（见 mk/variants.mk）；否则关掉 VMM 之后 build 目录里的旧 vmm .o
# 还会被链进去，而 make 完全察觉不到（.d 没有被 -include）。
#
# 与其它选项的关系：
#   - GUEST_LINUX=1 / VMM_TEST=1 需要一个能建 VM 的内核 → VMM=0 时直接报错。
#   - VNPU=1 只是 VMM 内部的一个透传设备 → VMM=0 时自动降为 0
#     （命令行显式写 VNPU=1 则报错，免得用户以为透传还会生效）。
VMM ?= 1
ifeq ($(filter $(VMM),0 1),)
$(error Invalid VMM value '$(VMM)'. Use VMM=0 or VMM=1)
endif

# vNPU：RK3588 NPU 寄存器透传给 guest（kernel/vmm/vdev/npu/vnpu.c）。
#   VNPU=1（默认）：编 vnpu.c；建 VM 时把 NPU 从宿主驱动手里拿走并注册
#                  0xFDAB0000 的 MMIO 透传，同时打开 NPU 恒等 DMA 窗口。
#   VNPU=0：整段不编 —— 不注册设备、不轮询三核中断、不开恒等 DMA 窗口，
#          NPU 留给宿主自己用。此时 rootfs 里的 guest DTB 也必须是不带
#          npu 节点的那份（GUEST_NPU=0 的默认行为）。
# 它同时改 CFLAGS 和**源文件列表**，所以必须进 _CFG_SIG（见 mk/variants.mk），
# 否则关了 vnpu 之后 build 目录里的 vnpu.o 还会被链进去。
VNPU ?= 1
ifeq ($(filter $(VNPU),0 1),)
$(error Invalid VNPU value '$(VNPU)'. Use VNPU=0 or VNPU=1)
endif

# VMM=0 时没有 VM，vnpu.c 也不编：默认值静默降为 0（让它进 _CFG_SIG 当
# 一个普通配置项），但命令行显式给了 VNPU=1 就报错 —— 静默忽略一个显式
# 选项比报错更糟。
ifeq ($(VMM),0)
ifeq ($(origin VNPU),command line)
ifneq ($(VNPU),0)
$(error VNPU=$(VNPU) requires VMM=1: there is no guest to pass the NPU through to)
endif
endif
override VNPU := 0
endif

# guest 的 vCPU 数量（aarch64）。
#   GUEST_VCPUS=1：默认单 vCPU。
#   GUEST_VCPUS=2/4/8/12：选对应 CPU 数的 DTB（linux-gicv3-smpN.dtb），并让
#                  guest_loader 建 N 个 vCPU 任务。宿主 SMP 可以小于它
#                  （比如 SMP=2 + GUEST_VCPUS=8），vCPU 任务在宿主核上分时。
# 它改变 CFLAGS 和 rootfs 里的 DTB，纳入 _CFG_SIG 强制全量重编。
GUEST_VCPUS ?= 1
ifeq ($(filter $(GUEST_VCPUS),1 2 4 8 12),)
$(error Invalid GUEST_VCPUS '$(GUEST_VCPUS)'. Use 1, 2, 4, 8 or 12)
endif

# 构建输出详细程度：
#   V=0（默认）每个文件只打一行摘要，例如 `  CC      kernel/mm/pmm.c`
#   V=1        打印完整编译/链接命令行（排错、看实际 CFLAGS 时用）
# Q 会被所有规则的命令前缀使用（@ 表示不回显该条命令）。
V ?= 0
ifeq ($(filter $(V),0 1),)
$(error Invalid V value '$(V)'. Use V=0 or V=1)
endif
ifeq ($(V),1)
Q :=
else
Q := @
endif

# 帧指针（backtrace 用）：FP=1 加 -fno-omit-frame-pointer，FP=0 不加。
#
# panic / 内核异常时的调用栈靠帧指针链走出来（kernel/debug/backtrace.c）。
# 默认开着 —— 默认关的话 backtrace 一上来只能给启发式扫描的噪声，看着像坏
# 了一样；要压性能时 FP=0 一行关掉。
#
# 代价：占掉一个通用寄存器（x86_64 rbp / aarch64 x29 / riscv64 s0），
# 全内核大约 1-3% 性能损失。FP=0 时 backtrace 退化为栈扫描 —— 能出东西，
# 但会有误报、也可能漏帧。
FP ?= 1
ifeq ($(filter $(FP),0 1),)
$(error Invalid FP value '$(FP)'. Use FP=0 or FP=1)
endif

# 目录设置
LIB_DIR         := lib
LIBC_DIR        := $(LIB_DIR)/libc
BUILD_ROOT      := build
BUILD_DIR       := $(BUILD_ROOT)/$(PLATFORM)
VENDOR_BUILD_DIR := $(BUILD_DIR)/vendor
INCLUDE_DIR     := include
BOOT_DIR        := boot
KERNEL_DIR      := kernel
PLATFORM_DIR    := platforms
TESTS_DIR       := tests
UNIT_TEST_DIR   := $(TESTS_DIR)/unit-test
TOOLS_DIR       := tools
FS_DIR          := fs
NET_DIR         := net

# 宿主 Python：tools/ 下的生成脚本（gen_platform.py / gen_kallsyms.py）用它
PYTHON ?= python3

# ─── §2  平台配置生成 ────────────────────────────────────────────────────────────
# 平台配置全部在 platforms/$(PLATFORM)/platform.conf 的 platform 表中。
# gen_platform.py 解析该文件，生成 platform.mk 和 platform_static.c。

_PLATFORM_CONF      := $(PLATFORM_DIR)/$(PLATFORM)/platform.conf
_HAVE_PLATFORM_CONF := $(wildcard $(_PLATFORM_CONF))

ifeq ($(_HAVE_PLATFORM_CONF),)
$(error No platform.conf found for PLATFORM=$(PLATFORM). Expected: $(_PLATFORM_CONF))
endif

override ARCH := $(shell sed -n 's/^[[:space:]]*arch[[:space:]]*=[[:space:]]*"\([^"]*\)".*/\1/p' $(_PLATFORM_CONF) | head -1)
ifeq ($(strip $(ARCH)),)
$(error Failed to infer ARCH from $(_PLATFORM_CONF))
endif

# QEMU user-net 的 SSH hostfwd 端口。三个架构同时跑时错开，避免抢同一个
# 127.0.0.1 端口；命令行可用 NET_SSH_PORT= 覆盖。
# QEMU user-net 的 HTTP hostfwd 端口（guest 8000 → 宿主 127.0.0.1）。
# 默认给 python -m http.server 用；三架构同样错开。可用 NET_HTTP_PORT= 覆盖。
ifeq ($(ARCH),aarch64)
NET_SSH_PORT ?= 2222
NET_HTTP_PORT ?= 18001
else ifeq ($(ARCH),riscv64)
NET_SSH_PORT ?= 2223
NET_HTTP_PORT ?= 18002
else ifeq ($(ARCH),x86_64)
NET_SSH_PORT ?= 2224
NET_HTTP_PORT ?= 18000
else
NET_SSH_PORT ?= 2222
NET_HTTP_PORT ?= 18000
endif

PLATFORM_MK  := $(BUILD_DIR)/platform.mk
$(shell python3 $(TOOLS_DIR)/gen_platform.py $(_PLATFORM_CONF) $(PLATFORM_MK) $(INCLUDE_DIR))
-include $(PLATFORM_MK)

# 平台配置依赖：凡是吃 PLATFORM_* / 内存布局 CFLAGS 的对象都挂到这两个文件上。
PLATFORM_CONFIG_DEPS := $(PLATFORM_MK) $(_PLATFORM_CONF)

ifeq ($(strip $(MEM_RAM_BASE)),)
$(error Failed to generate platform config from $(_PLATFORM_CONF))
endif

# ─── §3  日志标志 ────────────────────────────────────────────────────────────────
ifeq ($(LOG),none)
    LOG_LEVEL := 0
    LOG_DEFINE := -DLOG_LEVEL=0 -DLOG_NONE
else ifeq ($(LOG),error)
    LOG_LEVEL := 1
    LOG_DEFINE := -DLOG_LEVEL=1
else ifeq ($(LOG),warn)
    LOG_LEVEL := 2
    LOG_DEFINE := -DLOG_LEVEL=2
else ifeq ($(LOG),info)
    LOG_LEVEL := 3
    LOG_DEFINE := -DLOG_LEVEL=3
else ifeq ($(LOG),debug)
    LOG_LEVEL := 4
    LOG_DEFINE := -DLOG_LEVEL=4
else ifeq ($(LOG),trace)
    LOG_LEVEL := 5
    LOG_DEFINE := -DLOG_LEVEL=5
else
    $(error Invalid LOG level. Use: none, error, warn, info, debug, or trace)
endif

# ASSERT 开关已移除：断言恒为启用（见 include/libc/assert.h）。
# 显式传入时直接报错，而不是静默忽略——否则调用方会以为断言被关掉了。
ifneq ($(origin ASSERT),undefined)
    $(error ASSERT= is no longer supported; assertions are always enabled)
endif

MKDIR   := mkdir -p

# 顶层默认目标：早期 include 的 mk/*.mk 会定义目标，显式钉住 all（klog）。
.DEFAULT_GOAL := all
