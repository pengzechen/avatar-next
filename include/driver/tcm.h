/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   include/driver/tcm.h — K3 TCM（Tightly Coupled Memory）ABI

   硬件事实（K3 vendor DT，arch/riscv/boot/dts/spacemit/k3.dtsi）：

     tcm@0 {
         compatible = "spacemit,k1-tcm";
         reg = <0x0 0x0 0x0 0x4000000>;   // 64MiB 地址窗口
         cluster0_tcm@0       { reg = <0x00000 0x60000>; cpus = <cpu8 cpu9>;  };
         cluster0_tcm@60000   { reg = <0x60000 0x60000>; cpus = <cpu8 cpu9>;  };
         cluster0_tcm@c0000   { reg = <0xc0000 0x60000>; cpus = <cpu10 cpu11>;};
         cluster0_tcm@120000  { reg = <0x120000 0x60000>; cpus = <cpu10 cpu11>;};
         cluster1_tcm@2000000 { reg = <0x2000000 0x60000>; cpus = <cpu12 cpu13>;};
         ...
         cluster1_tcm@2120000 { reg = <0x2120000 0x60000>; cpus = <cpu14 cpu15>;};
     };

   注意两个 cluster 的物理地址不是连续的：cluster0 在 0x0..0x180000，
   cluster1 在 0x2000000..0x2180000。用户态看到的是**逻辑连续**的
   8 个 block（block i 在 mmap 偏移 i*0x60000），由 mmap 逐块映射到
   对应的物理 block。不要把“逻辑偏移”直接当物理地址用。
*/

#ifndef AVATAR_DRIVER_TCM_H
#define AVATAR_DRIVER_TCM_H

#include "types.h"

#define K3_TCM_BLOCK_SIZE 0x60000UL
#define K3_TCM_BLOCK_NUM  8U
#define K3_TCM_SIZE       (K3_TCM_BLOCK_SIZE * K3_TCM_BLOCK_NUM)

/* vendor /dev/tcm 的 ioctl 编号（_IOR/_IOWR('c', 7/9, int)） */
#define TCM_IOC_INFO  0x80086307UL
#define TCM_IOC_BLOCK 0xC0086309UL

struct tcm_info {
    uint64_t base;       /* vendor: parent phys，K3 为 0 */
    uint64_t block_size; /* 0x60000 */
    uint64_t block_num;  /* 8 */
};

struct tcm_block_info {
    uint32_t block_id;
    uint32_t reserved;
    uint64_t phys;
    uint64_t size;
    uint64_t cpu_mask;
};

#if defined(PLATFORM_K3)
/* K3 的 8 个物理 block，顺序与 DT 子节点一致 */
extern const uint64_t g_k3_tcm_phys[K3_TCM_BLOCK_NUM];
extern const uint64_t g_k3_tcm_cpu_mask[K3_TCM_BLOCK_NUM];
#endif

#endif /* AVATAR_DRIVER_TCM_H */
