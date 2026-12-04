/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   driver/blk/virtio_blk.c — virtio-blk（MMIO transport）根块设备

   只实现根盘需要的同步读写：
     - 一个 virtqueue（queue 0）
     - VIRTIO_BLK_T_IN / T_OUT，每次最多 64 KiB bounce buffer
     - 轮询 used ring，不依赖中断

   构建：BLOCK=virtio（或 ROOTFS=virtio）。QEMU 侧：
     -drive file=rootfs.img,if=none,id=rootfs,format=raw \
     -device virtio-blk-device,drive=rootfs

   注意：virtio 模式下 rootfs 镜像的写会真正落盘；ramblk 模式的写只改 RAM。
*/

#include "driver/block.h"
#include "driver/driver.h"
#include "klog.h"
#include "mm/kmalloc.h"
#include "mm/mm_vm.h"
#include "mm/pmm.h"
#include "mmio.h"
#include "spinlock.h"
#include "string.h"
#include "barrier.h"
#include "driver/time.h"
#include "arch.h"

#include <ext4_blockdev.h>
#include <ext4_errno.h>

/* ── virtio MMIO 寄存器（与 virtio_net 同一套） ─────────────────── */
#define VIRTIO_MMIO_MAGIC_VALUE         0x000U
#define VIRTIO_MMIO_VERSION             0x004U
#define VIRTIO_MMIO_DEVICE_ID           0x008U
#define VIRTIO_MMIO_VENDOR_ID           0x00cU
#define VIRTIO_MMIO_DEVICE_FEATURES     0x010U
#define VIRTIO_MMIO_DEVICE_FEATURES_SEL 0x014U
#define VIRTIO_MMIO_DRIVER_FEATURES     0x020U
#define VIRTIO_MMIO_DRIVER_FEATURES_SEL 0x024U
#define VIRTIO_MMIO_GUEST_PAGE_SIZE     0x028U
#define VIRTIO_MMIO_QUEUE_SEL           0x030U
#define VIRTIO_MMIO_QUEUE_NUM_MAX       0x034U
#define VIRTIO_MMIO_QUEUE_NUM           0x038U
#define VIRTIO_MMIO_QUEUE_ALIGN         0x03cU
#define VIRTIO_MMIO_QUEUE_PFN           0x040U
#define VIRTIO_MMIO_QUEUE_READY         0x044U
#define VIRTIO_MMIO_QUEUE_NOTIFY        0x050U
#define VIRTIO_MMIO_INTERRUPT_STATUS    0x060U
#define VIRTIO_MMIO_INTERRUPT_ACK       0x064U
#define VIRTIO_MMIO_STATUS              0x070U
#define VIRTIO_MMIO_QUEUE_DESC_LOW      0x080U
#define VIRTIO_MMIO_QUEUE_DESC_HIGH     0x084U
#define VIRTIO_MMIO_QUEUE_DRIVER_LOW    0x090U
#define VIRTIO_MMIO_QUEUE_DRIVER_HIGH   0x094U
#define VIRTIO_MMIO_QUEUE_DEVICE_LOW    0x0a0U
#define VIRTIO_MMIO_QUEUE_DEVICE_HIGH   0x0a4U
#define VIRTIO_MMIO_CONFIG              0x100U

#define VIRTIO_MMIO_MAGIC      0x74726976U
#define VIRTIO_DEVICE_ID_BLOCK 2U

#define VIRTIO_STATUS_ACKNOWLEDGE 0x01U
#define VIRTIO_STATUS_DRIVER      0x02U
#define VIRTIO_STATUS_DRIVER_OK   0x04U
#define VIRTIO_STATUS_FEATURES_OK 0x08U
#define VIRTIO_STATUS_FAILED      0x80U

#define VIRTIO_F_VERSION_1      32U
#define VIRTIO_RING_F_EVENT_IDX 29U

#define VRING_DESC_F_NEXT  1U
#define VRING_DESC_F_WRITE 2U

#define VIRTIO_BLK_T_IN    0U
#define VIRTIO_BLK_T_OUT   1U
#define VIRTIO_BLK_T_FLUSH 4U

#define VIRTIO_BLK_QUEUE_SIZE  8U
#define VIRTIO_BLK_SECTOR      512U
#define VIRTIO_BLK_MAX_SECTORS (64U * 1024U / VIRTIO_BLK_SECTOR)

#ifndef DEVICE_BLOCK_BASE_RAW
#define DEVICE_BLOCK_BASE_RAW 0U
#endif

#ifndef DEVICE_MMIO_NEEDS_VMA
#define DEVICE_MMIO_NEEDS_VMA 0
#endif

#if DEVICE_MMIO_NEEDS_VMA
#define VIRTIO_BLK_PLATFORM_BASE ((uintptr_t)DEVICE_BLOCK_BASE_RAW + KERNEL_VMA)
#else
#define VIRTIO_BLK_PLATFORM_BASE ((uintptr_t)DEVICE_BLOCK_BASE_RAW)
#endif

typedef struct PACKED virtq_desc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
} virtq_desc_t;

typedef struct PACKED virtq_avail {
    uint16_t flags;
    uint16_t idx;
    uint16_t ring[VIRTIO_BLK_QUEUE_SIZE];
    uint16_t used_event;
} virtq_avail_t;

typedef struct PACKED virtq_used_elem {
    uint32_t id;
    uint32_t len;
} virtq_used_elem_t;

typedef struct PACKED virtq_used {
    uint16_t flags;
    uint16_t idx;
    virtq_used_elem_t ring[VIRTIO_BLK_QUEUE_SIZE];
    uint16_t avail_event;
} virtq_used_t;

typedef struct ALIGNED(4096) virtio_blk_queue {
    virtq_desc_t desc[VIRTIO_BLK_QUEUE_SIZE];
    virtq_avail_t avail;
    uint8_t pad[4096 - sizeof(virtq_desc_t) * VIRTIO_BLK_QUEUE_SIZE - sizeof(virtq_avail_t)];
    virtq_used_t used;
} virtio_blk_queue_t;

typedef struct PACKED virtio_blk_req_hdr {
    uint32_t type;
    uint32_t reserved;
    uint64_t sector;
} virtio_blk_req_hdr_t;

static struct {
    uintptr_t base;
    uint32_t version;
    uint64_t capacity; /* sectors */
    virtio_blk_queue_t *queue;
    uint64_t queue_pa;
    uint8_t *dma;
    uint64_t dma_pa;
    virtio_blk_req_hdr_t *hdr;
    uint8_t *status;
    uint64_t req_pa;
    uint16_t last_used;
    spinlock_t lock;
    bool ready;
} g_vblk;

static inline uint32_t vb_read(uint32_t off)
{
    return read32((void *)(g_vblk.base + off));
}

static inline void vb_write(uint32_t off, uint32_t val)
{
    write32(val, (void *)(g_vblk.base + off));
}

static int vb_wait_used(void)
{
    uint64_t start = timer_get_uptime_ms();
    while (g_vblk.queue->used.idx == g_vblk.last_used) {
        if (timer_get_uptime_ms() - start > 5000U) {
            KLOG_ERROR("[virtio-blk] request timeout\n");
            return -1;
        }
        barrier_compiler();
    }
    g_vblk.last_used++;
    return 0;
}

static int vb_request(uint32_t type, uint64_t sector, void *data, uint32_t bytes)
{
    virtio_blk_queue_t *q = g_vblk.queue;

    g_vblk.hdr->type = type;
    g_vblk.hdr->reserved = 0;
    g_vblk.hdr->sector = sector;
    *g_vblk.status = 0xffU;

    q->desc[0].addr = g_vblk.req_pa;
    q->desc[0].len = sizeof(virtio_blk_req_hdr_t);
    q->desc[0].flags = VRING_DESC_F_NEXT;
    q->desc[0].next = 1;

    q->desc[1].addr = g_vblk.dma_pa;
    q->desc[1].len = bytes;
    q->desc[1].flags = VRING_DESC_F_NEXT | (type == VIRTIO_BLK_T_IN ? VRING_DESC_F_WRITE : 0U);
    q->desc[1].next = 2;

    q->desc[2].addr = g_vblk.req_pa + 64U;
    q->desc[2].len = 1;
    q->desc[2].flags = VRING_DESC_F_WRITE;
    q->desc[2].next = 0;

    if (type == VIRTIO_BLK_T_OUT && bytes)
        memcpy(g_vblk.dma, data, bytes);

    q->avail.ring[q->avail.idx % VIRTIO_BLK_QUEUE_SIZE] = 0;
    wmb();
    q->avail.idx++;
    wmb();
    vb_write(VIRTIO_MMIO_QUEUE_NOTIFY, 0);

    if (vb_wait_used() != 0)
        return -1;
    rmb();

    uint8_t status = *g_vblk.status;
    vb_write(VIRTIO_MMIO_INTERRUPT_ACK, 0xffffffffU);
    if (status != 0U) {
        KLOG_ERROR("[virtio-blk] request type=%u sector=%llu status=%u\n", type, (unsigned long long)sector, status);
        return -1;
    }

    if (type == VIRTIO_BLK_T_IN && bytes)
        memcpy(data, g_vblk.dma, bytes);
    return 0;
}

static int virtblk_open(struct ext4_blockdev *bdev)
{
    (void)bdev;
    return EOK;
}

static int virtblk_bread(struct ext4_blockdev *bdev, void *buf, uint64_t blk_id, uint32_t blk_cnt)
{
    (void)bdev;
    uint64_t flags;
    int rc = 0;
    spin_lock_irqsave(&g_vblk.lock, &flags);
    while (blk_cnt) {
        uint32_t n = blk_cnt > VIRTIO_BLK_MAX_SECTORS ? VIRTIO_BLK_MAX_SECTORS : blk_cnt;
        rc = vb_request(VIRTIO_BLK_T_IN, blk_id, buf, n * VIRTIO_BLK_SECTOR);
        if (rc)
            break;
        blk_id += n;
        blk_cnt -= n;
        buf = (uint8_t *)buf + n * VIRTIO_BLK_SECTOR;
    }
    spin_unlock_irqrestore(&g_vblk.lock, flags);
    return rc == 0 ? EOK : EIO;
}

static int virtblk_bwrite(struct ext4_blockdev *bdev, const void *buf, uint64_t blk_id, uint32_t blk_cnt)
{
    (void)bdev;
    uint64_t flags;
    int rc = 0;
    spin_lock_irqsave(&g_vblk.lock, &flags);
    while (blk_cnt) {
        uint32_t n = blk_cnt > VIRTIO_BLK_MAX_SECTORS ? VIRTIO_BLK_MAX_SECTORS : blk_cnt;
        rc = vb_request(VIRTIO_BLK_T_OUT, blk_id, (void *)buf, n * VIRTIO_BLK_SECTOR);
        if (rc)
            break;
        blk_id += n;
        blk_cnt -= n;
        buf = (const uint8_t *)buf + n * VIRTIO_BLK_SECTOR;
    }
    spin_unlock_irqrestore(&g_vblk.lock, flags);
    return rc == 0 ? EOK : EIO;
}

static int virtblk_close(struct ext4_blockdev *bdev)
{
    (void)bdev;
    return EOK;
}

EXT4_BLOCKDEV_STATIC_INSTANCE(g_virtblk_bdev, VIRTIO_BLK_SECTOR, 0, virtblk_open, virtblk_bread, virtblk_bwrite,
                              virtblk_close, NULL, NULL);

static void vb_reset(void)
{
    vb_write(VIRTIO_MMIO_STATUS, 0);
    while (vb_read(VIRTIO_MMIO_STATUS) != 0U)
        barrier_compiler();
}

static int vb_setup_queue(void)
{
    vb_write(VIRTIO_MMIO_QUEUE_SEL, 0);
    uint32_t max = vb_read(VIRTIO_MMIO_QUEUE_NUM_MAX);
    if (max < VIRTIO_BLK_QUEUE_SIZE) {
        KLOG_ERROR("[virtio-blk] queue too small max=%u\n", max);
        return -1;
    }

    uint32_t pages = (uint32_t)((sizeof(virtio_blk_queue_t) + 4095U) / 4096U);
    g_vblk.queue = (virtio_blk_queue_t *)kalloc_pages(pages);
    if (!g_vblk.queue)
        return -1;
    memset(g_vblk.queue, 0, (size_t)pages * 4096U);
    g_vblk.queue_pa = virt_to_phys(g_vblk.queue);

    vb_write(VIRTIO_MMIO_QUEUE_NUM, VIRTIO_BLK_QUEUE_SIZE);
    if (g_vblk.version == 2U) {
        vb_write(VIRTIO_MMIO_QUEUE_DESC_LOW, (uint32_t)g_vblk.queue_pa);
        vb_write(VIRTIO_MMIO_QUEUE_DESC_HIGH, (uint32_t)(g_vblk.queue_pa >> 32));
        uint64_t avail_pa = g_vblk.queue_pa + offsetof(virtio_blk_queue_t, avail);
        vb_write(VIRTIO_MMIO_QUEUE_DRIVER_LOW, (uint32_t)avail_pa);
        vb_write(VIRTIO_MMIO_QUEUE_DRIVER_HIGH, (uint32_t)(avail_pa >> 32));
        uint64_t used_pa = g_vblk.queue_pa + offsetof(virtio_blk_queue_t, used);
        vb_write(VIRTIO_MMIO_QUEUE_DEVICE_LOW, (uint32_t)used_pa);
        vb_write(VIRTIO_MMIO_QUEUE_DEVICE_HIGH, (uint32_t)(used_pa >> 32));
        wmb();
        vb_write(VIRTIO_MMIO_QUEUE_READY, 1);
    } else {
        vb_write(VIRTIO_MMIO_GUEST_PAGE_SIZE, 4096);
        vb_write(VIRTIO_MMIO_QUEUE_ALIGN, 4096);
        vb_write(VIRTIO_MMIO_QUEUE_PFN, (uint32_t)(g_vblk.queue_pa >> 12));
    }
    return 0;
}

static int virtblk_probe(const device_t *dev)
{
    (void)dev;
    g_vblk.base = VIRTIO_BLK_PLATFORM_BASE;
    if (!g_vblk.base) {
        KLOG_WARN("[virtio-blk] no block.base in platform config\n");
        return -1;
    }

    /*
       QEMU 的 virtio-mmio 槽位从高往低分配：有 virtio-net 时网卡占最高槽，
       块设备在它下面；没有网卡时块设备自己占最高槽。所以从平台给的候选
       地址向 ± 扫几个槽，避免 run-fs（无网卡）时找错。
    */
    uint32_t magic = 0, version = 0, device = 0;
    uintptr_t cand = g_vblk.base;
#if ARCH_RISCV64
    const uintptr_t step = 0x1000U;
#else
    const uintptr_t step = 0x200U;
#endif
    const int order[] = { 0, 1, -1, 2, -2, 3, -3 };
    bool found = false;
    for (unsigned i = 0; i < sizeof(order) / sizeof(order[0]); i++) {
        uintptr_t b = cand + (intptr_t)order[i] * step;
        g_vblk.base = b;
        magic = vb_read(VIRTIO_MMIO_MAGIC_VALUE);
        version = vb_read(VIRTIO_MMIO_VERSION);
        device = vb_read(VIRTIO_MMIO_DEVICE_ID);
        if (magic == VIRTIO_MMIO_MAGIC && (version == 1U || version == 2U) && device == VIRTIO_DEVICE_ID_BLOCK) {
            found = true;
            break;
        }
    }
    if (!found) {
        KLOG_WARN("[virtio-blk] no device near 0x%lx (magic=0x%x version=%u id=%u)\n", (unsigned long)cand, magic,
                  version, device);
        return -1;
    }
    g_vblk.version = version;

    vb_reset();
    vb_write(VIRTIO_MMIO_STATUS, VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER);

    vb_write(VIRTIO_MMIO_DEVICE_FEATURES_SEL, 0);
    uint64_t features = vb_read(VIRTIO_MMIO_DEVICE_FEATURES);
    vb_write(VIRTIO_MMIO_DEVICE_FEATURES_SEL, 1);
    features |= (uint64_t)vb_read(VIRTIO_MMIO_DEVICE_FEATURES) << 32;

    uint64_t want = 0;
    if (version == 2U) {
        if (!(features & (1ULL << VIRTIO_F_VERSION_1))) {
            KLOG_ERROR("[virtio-blk] lacks VIRTIO_F_VERSION_1\n");
            vb_write(VIRTIO_MMIO_STATUS, VIRTIO_STATUS_FAILED);
            return -1;
        }
        want = 1ULL << VIRTIO_F_VERSION_1;
    }
    vb_write(VIRTIO_MMIO_DRIVER_FEATURES_SEL, 0);
    vb_write(VIRTIO_MMIO_DRIVER_FEATURES, (uint32_t)want);
    vb_write(VIRTIO_MMIO_DRIVER_FEATURES_SEL, 1);
    vb_write(VIRTIO_MMIO_DRIVER_FEATURES, (uint32_t)(want >> 32));

    if (version == 2U) {
        vb_write(VIRTIO_MMIO_STATUS, vb_read(VIRTIO_MMIO_STATUS) | VIRTIO_STATUS_FEATURES_OK);
        if (!(vb_read(VIRTIO_MMIO_STATUS) & VIRTIO_STATUS_FEATURES_OK)) {
            KLOG_ERROR("[virtio-blk] FEATURES_OK rejected\n");
            vb_write(VIRTIO_MMIO_STATUS, VIRTIO_STATUS_FAILED);
            return -1;
        }
    }

    if (vb_setup_queue() != 0) {
        vb_write(VIRTIO_MMIO_STATUS, VIRTIO_STATUS_FAILED);
        return -1;
    }

    uint32_t cap_lo = vb_read(VIRTIO_MMIO_CONFIG);
    uint32_t cap_hi = vb_read(VIRTIO_MMIO_CONFIG + 4);
    g_vblk.capacity = (uint64_t)cap_lo | ((uint64_t)cap_hi << 32);
    if (!g_vblk.capacity || g_vblk.capacity > (1ULL << 40)) {
        KLOG_ERROR("[virtio-blk] bad capacity=%llu\n", (unsigned long long)g_vblk.capacity);
        return -1;
    }

    g_vblk.dma = (uint8_t *)kalloc_pages(VIRTIO_BLK_MAX_SECTORS * VIRTIO_BLK_SECTOR / 4096U);
    uint8_t *req = (uint8_t *)kalloc_pages(1);
    if (!g_vblk.dma || !req) {
        KLOG_ERROR("[virtio-blk] out of memory for bounce buffers\n");
        return -1;
    }
    memset(g_vblk.dma, 0, VIRTIO_BLK_MAX_SECTORS * VIRTIO_BLK_SECTOR);
    memset(req, 0, 4096);
    g_vblk.dma_pa = virt_to_phys(g_vblk.dma);
    g_vblk.req_pa = virt_to_phys(req);
    g_vblk.hdr = (virtio_blk_req_hdr_t *)req;
    g_vblk.status = req + 64;

    vb_write(VIRTIO_MMIO_STATUS, vb_read(VIRTIO_MMIO_STATUS) | VIRTIO_STATUS_DRIVER_OK);
    g_vblk.ready = true;

    g_virtblk_bdev.bdif->ph_bcnt = g_vblk.capacity;
    g_virtblk_bdev.part_size = g_vblk.capacity * VIRTIO_BLK_SECTOR;

    KLOG_INFO("[virtio-blk] base=0x%lx version=%u capacity=%lluMB sectors=%llu\n", (unsigned long)g_vblk.base, version,
              (unsigned long long)(g_vblk.capacity * 512ULL >> 20), (unsigned long long)g_vblk.capacity);

    return block_register_root(&g_virtblk_bdev);
}

DRIVER_ENTRY(driver_virtio_blk) = {
    .name = "virtio-blk",
    .cls = DRV_STORAGE,
    .phase = DRV_PHASE_STORAGE,
    .start_phase = DRV_PHASE_COUNT,
    .probe = virtblk_probe,
};
