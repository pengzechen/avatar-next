/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   fs/pseudofs/tcm_dev.c — /dev/tcm（K3）

   Phase 1 的最小 ABI：mmap + 两个 info ioctl，和 vendor /dev/tcm 对齐。
   用户态 mmap 3 MiB，看到的是逻辑连续的 8 个 384 KiB block；真正的
   物理 block 由 kernel/linux/mm/mmap.c 的 map_tcm_buf() 逐块映射
   （cluster1 在 0x2000000，不是紧接 cluster0）。

   权限：V1 只允许 root。TCM 是全局 scratchpad，Phase 2 再引入
   per-job 配额/refcount/清零；现在不要在接口上假装已经隔离。
*/

#include "fs/pseudofs.h"
#include "pseudofs_internal.h"
#include "driver/tcm.h"
#include "task/task.h"
#include "linux/syscall_internal.h"

#define TCM_EPERM  1
#define TCM_EINVAL 22
#define TCM_ENOSYS 38

#if defined(PLATFORM_K3)

const uint64_t g_k3_tcm_phys[K3_TCM_BLOCK_NUM] = {
    0x0000000ULL,
    0x0060000ULL,
    0x00c0000ULL,
    0x0120000ULL,
    0x2000000ULL,
    0x2060000ULL,
    0x20c0000ULL,
    0x2120000ULL,
};

const uint64_t g_k3_tcm_cpu_mask[K3_TCM_BLOCK_NUM] = {
    (1ULL << 8) | (1ULL << 9),
    (1ULL << 8) | (1ULL << 9),
    (1ULL << 10) | (1ULL << 11),
    (1ULL << 10) | (1ULL << 11),
    (1ULL << 12) | (1ULL << 13),
    (1ULL << 12) | (1ULL << 13),
    (1ULL << 14) | (1ULL << 15),
    (1ULL << 14) | (1ULL << 15),
};

static bool tcm_is_root(void)
{
    task_t *t = task_current();
    return t && t->uid == 0;
}

int tcm_dev_ioctl(int nid, uint64_t req, void *argp)
{
    (void)nid;

    if (!tcm_is_root())
        return -TCM_EPERM;
    if (!argp)
        return -TCM_EINVAL;

    switch ((uint32_t)req) {
    case TCM_IOC_INFO: {
        struct tcm_info info;

        info.base = 0;
        info.block_size = K3_TCM_BLOCK_SIZE;
        info.block_num = K3_TCM_BLOCK_NUM;

        if (copy_to_user_bytes(&info, argp, sizeof(info)) < 0)
            return -TCM_EINVAL;
        return 0;
    }
    case TCM_IOC_BLOCK: {
        struct tcm_block_info bi;

        if (!argp || copy_from_user_bytes(argp, &bi, sizeof(bi)) < 0)
            return -TCM_EINVAL;
        if (bi.block_id >= K3_TCM_BLOCK_NUM)
            return -TCM_EINVAL;

        bi.reserved = 0;
        bi.phys = g_k3_tcm_phys[bi.block_id];
        bi.size = K3_TCM_BLOCK_SIZE;
        bi.cpu_mask = g_k3_tcm_cpu_mask[bi.block_id];

        if (copy_to_user_bytes(&bi, argp, sizeof(bi)) < 0)
            return -TCM_EINVAL;
        return 0;
    }
    default:
        return -TCM_ENOSYS;
    }
}

#else /* !PLATFORM_K3 */

int tcm_dev_ioctl(int nid, uint64_t req, void *argp)
{
    (void)nid;
    (void)req;
    (void)argp;
    return -TCM_ENOSYS;
}

#endif
