/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   mm/mmap.c - sys_mmap 实现(包含匿名映射与文件映射)

   从 kernel/linux/syscall.c 迁出。文件映射通过 VFS 读取文件内容。
*/
#include "linux/syscall.h"
#include "linux/syscall_internal.h"
#include "linux/fs/fd/fd_pool.h"
#include "klog.h"
#include "task/task.h"
#include "mm/mm_vm.h"
#include "mm/pmm.h"
#include "string.h"
#include "arch.h"
#include "mm/vm_user.h"
#include "mm/user_layout.h"
#include "mm/shared_page.h"
#include "fs/vfs.h"
#include "driver/npu.h"
#include "rt/rt_worker.h" /* /dev/rtctl 共享页：mmap offset = worker_id << PAGE_SHIFT */
#if defined(PLATFORM_K3)
#include "driver/tcm.h"
#endif

extern task_t g_task_pool[];
extern bool g_slot_occupied[];

/*
   PROT_NONE 的语义：保留虚拟地址区间，但不建立任何可访问映射。
   以前 mmap 完全忽略 prot，PROT_NONE 也映射成 RWX —— 以它当"坏地址"的
   LTP 用例（tst_get_bad_addr）于是拿到一个可读写页，期望的 EFAULT 永远
   不会出现（uname02/setrlimit05/chdir04 都栽在这里）。

   真正的页权限模型(mprotect 改 PTE)仍未实现；这里只保证 PROT_NONE 的
   区间确实不可访问，与 Linux 的 guard page 语义一致。
*/
#define PROT_READ_AVATAR  0x1
#define PROT_WRITE_AVATAR 0x2
#define PROT_EXEC_AVATAR  0x4

static bool mmap_prot_is_none(int prot)
{
    return (prot & (PROT_READ_AVATAR | PROT_WRITE_AVATAR | PROT_EXEC_AVATAR)) == 0;
}

static uint64_t shared_mmap_next(task_t *current)
{
    uint64_t next = current->mm->mmap_next;

    for (uint32_t i = 0; i < TASK_MAX; i++) {
        task_t *task = &g_task_pool[i];
        if (!g_slot_occupied[i] || !task_is_live_user(task))
            continue;
        if (task->mm->pgd == current->mm->pgd && task->mm->mmap_next > next)
            next = task->mm->mmap_next;
    }

    return next;
}

static void sync_shared_mmap_next(task_t *current, uint64_t next)
{
    for (uint32_t i = 0; i < TASK_MAX; i++) {
        task_t *task = &g_task_pool[i];
        if (!g_slot_occupied[i] || !task_is_live_user(task))
            continue;
        if (task->mm->pgd == current->mm->pgd && task->mm->mmap_next < next)
            task->mm->mmap_next = next;
    }
}

static int mmap_user_range_ok(uint64_t start, uint64_t size)
{
    uint64_t stack_bottom = USER_STACK_TOP - USER_STACK_SIZE;

    if (size == 0 || start + size < start)
        return 0;
    if (start < PAGE_SIZE)
        return 0;
    if (start + size > stack_bottom)
        return 0;
    return 1;
}

static uint64_t mmap_find_gap(task_t *current, uint64_t size)
{
    void *pgd = phys_to_virt((uint64_t)current->mm->pgd);
    uint64_t lo = ALIGN_UP(current->mm->heap_end, PAGE_SIZE);
    uint64_t hi = USER_STACK_TOP - USER_STACK_SIZE;
    uint64_t need = size / PAGE_SIZE;
    uint64_t run = 0;
    uint64_t cand = 0;

    for (uint64_t va = lo; va + size <= hi; va += PAGE_SIZE) {
        if (mm_vm_get_paddr(pgd, va) == 0) {
            if (run == 0)
                cand = va;
            if (++run >= need)
                return cand;
        } else {
            run = 0;
        }
    }
    return 0;
}

static void sync_shared_mmap_next_to(task_t *current, uint64_t val)
{
    for (uint32_t i = 0; i < TASK_MAX; i++) {
        task_t *task = &g_task_pool[i];
        if (!g_slot_occupied[i] || !task_is_live_user(task))
            continue;
        if (task->mm->pgd == current->mm->pgd)
            task->mm->mmap_next = val;
    }
}

uint64_t sys_munmap(uint64_t addr, uint64_t len)
{
    task_t *current = task_current();
    if (!current || !current->is_user_process || current->mm->pgd == NULL)
        return (uint64_t)(int64_t)-EINVAL;
    if (len == 0 || (addr & (PAGE_SIZE - 1)) != 0)
        return (uint64_t)(int64_t)-EINVAL;

    uint64_t size = ALIGN_UP(len, PAGE_SIZE);
    /* vm_unmap_user_range 的副作用是必须的, 只是返回值目前只有下面那条
       被注释掉的调试日志在用 —— 所以标 UNUSED 而不是删掉整个调用。
    */
    uint64_t freed UNUSED = vm_unmap_user_range((uint64_t)current->mm->pgd, addr, size);

    uint64_t top = addr + size;
    uint64_t next = shared_mmap_next(current);
    /* KLOG_SYSCALL("[munmap] pid=%d addr=0x%llx len=0x%llx size=0x%llx top=0x%llx next=0x%llx freed=%llu\n",
               current->id, addr, len, size, top, next, freed);
    */
    if (top >= next) {
        void *pgd = phys_to_virt((uint64_t)current->mm->pgd);
        uint64_t new_next = addr;
        /*
           回退下限是本进程 mmap 区的基址, 不是 heap_end。

           原来写的是 heap_end(~0x153000), 比 mmap 基址(PIE 0x50000000)
           低得多 —— 把一个进程的 mmap 页全部 munmap 掉之后, mmap_next 会
           一路缩到 heap 里面去, 下一次 mmap 就在堆区分配, 和 brk 打架。
           mmap_user_range_ok() 只挡栈顶和 0 页, 拦不住这种分配。

           顺带这也是 fork 拷贝 mmap 区的前提：[mmap_base, mmap_next) 要
           能覆盖该进程全部 mmap 映射, 就得保证 mmap_next 永不小于基址。
        */
        uint64_t lo = current->mm->mmap_base;
        int budget = 512;
        while (new_next > lo && budget-- > 0) {
            if (mm_vm_get_paddr(pgd, new_next - PAGE_SIZE) != 0)
                break;
            new_next -= PAGE_SIZE;
        }
        if (new_next < next) {
            /* KLOG_SYSCALL("[munmap] pid=%d shrink mmap_next: 0x%llx -> 0x%llx lo=0x%llx\n",
                       current->id, next, new_next, lo);
            */
            sync_shared_mmap_next_to(current, new_next);
        }
    }

    return 0;
}

/*
   把一段物理连续的缓冲区逐页映射进用户地址空间。

   ION 与 dma-buf 的句柄不同(一个是 ion handle, 一个是 dma_buf 表下标),
   但 fd 的 get_phys 只交出 (pa, size)，"逐页 mmap"这一段对二者完全一样。
   尤其 riscv 那个 PTE_NOFREE 位：漏掉一处就会出现「能读, 但页随时会被
   回收」的怪象，两处各写一遍迟早漏一个。

   返回 0 表示映射完成；否则返回要原样交给用户态的负 errno。
   注意 -1 与 MMAP_FAILED 是同一个值(syscall_internal.h:179),
   所以调用方 `return (uint64_t)(int64_t)rc;` 对两种情况都对。
*/
static int map_contiguous_buf(task_t *current, void *pgd, uint64_t map_addr, uint64_t map_size, uint64_t pa,
                              uint64_t flags, const char *tag, int fd, uint64_t handle)
{
    for (uint64_t page_off = 0; page_off < map_size; page_off += PAGE_SIZE) {
        uint64_t va = map_addr + page_off;
        uint64_t page_pa = pa + page_off;

        if ((flags & MAP_FIXED) != 0 && mm_vm_get_paddr(pgd, va) != 0)
            vm_unmap_user_range((uint64_t)current->mm->pgd, va, PAGE_SIZE);
        if (mm_vm_map_pages(pgd, va, page_pa, 1, VM_PERM_USER) != 0) {
            KLOG_WARN("[mmap] %s map failed: fd=%d handle=%llu va=0x%llx pa=0x%llx\n", tag, fd,
                      (unsigned long long)handle, (unsigned long long)va, (unsigned long long)page_pa);
            return -1;
        }
        /*
           标成"设备缓冲"：这一页归 dma_buf / ION 的句柄所有, 不归这个映射。

           不标的话 munmap 会把它释放回 PMM, 而句柄仍然指着它 —— 随后
           close(fd) 再释放一次(双重释放), 中间那段时间这些页随时会被
           分配给别的用途：对 NPU 缓冲区来说就是"设备往别人的内存里写"。
           实测症状是满屏 `PMM: partial free detected: ... actually_freed=0`。

           这里不能用 NOFREE 顶替：NOFREE 的语义是"最后一个映射退出
           就释放", 而设备缓冲归句柄所有 —— 只要句柄还开着, 任何映射退出
           都不该释放。详见 include/arch/aarch64/mmu.h 里 PTE_KEEP 的说明。
        */
        mm_vm_set_pte_keep(pgd, va);
    }

    /* MAP_FIXED 也要抬高 mmap_next 高水位：musl 的 pthread 栈等固定
       映射如果落在高水位之上，fork 的 [mmap_base, mmap_next) 就漏掉，
       子进程 execve 时读 argv/路径会 EFAULT。 */
    sync_shared_mmap_next(current, map_addr + map_size);
    return 0;
}

#if defined(PLATFORM_K3)
/*
   把 TCM 的逻辑连续窗口映射进用户地址空间。

   用户看到 block i 在 offset i*0x60000；物理上 cluster0 的 4 个 block
   在 0x0..0x180000，cluster1 的 4 个 block 在 0x2000000..0x2180000。
   所以不能像普通 dma-buf 那样“一个 pa + 连续长度”，必须逐 block
   计算物理地址。TCM 不是 RAM，页归 TCM 硬件所有，统一打 PTE_KEEP。
*/
static int map_tcm_buf(task_t *current, void *pgd, uint64_t map_addr, uint64_t map_size, uint64_t offset,
                       uint64_t flags)
{
    for (uint64_t page_off = 0; page_off < map_size; page_off += PAGE_SIZE) {
        uint64_t va = map_addr + page_off;
        uint64_t logical = offset + page_off;
        uint32_t block = (uint32_t)(logical / K3_TCM_BLOCK_SIZE);
        uint64_t block_off = logical % K3_TCM_BLOCK_SIZE;

        if (block >= K3_TCM_BLOCK_NUM)
            return -1;
        uint64_t pa = g_k3_tcm_phys[block] + block_off;

        if ((flags & MAP_FIXED) != 0 && mm_vm_get_paddr(pgd, va) != 0)
            vm_unmap_user_range((uint64_t)current->mm->pgd, va, PAGE_SIZE);
        if (mm_vm_map_pages(pgd, va, pa, 1, VM_PERM_USER) != 0)
            return -1;
        mm_vm_set_pte_keep(pgd, va);
    }

    /* MAP_FIXED 也要抬高 mmap_next 高水位：musl 的 pthread 栈等固定
       映射如果落在高水位之上，fork 的 [mmap_base, mmap_next) 就漏掉，
       子进程 execve 时读 argv/路径会 EFAULT。 */
    sync_shared_mmap_next(current, map_addr + map_size);
    return 0;
}
#endif

/*
   sys_mprotect - 够用的页保护实现

   本内核没有完整的 VMA / PTE 权限模型，但两个真实用例必须支持：
     1. musl 的 pthread 栈：mmap(PROT_NONE) 保留地址区间，然后
        mprotect(栈区, PROT_READ|PROT_WRITE) —— 必须把中间那段补成可用
        的零页，否则任何 pthread_create 都会在第一次写栈时 SIGSEGV。
     2. 以 PROT_NONE 当"坏地址"的 EFAULT 检查（LTP tst_get_bad_addr）：
        mmap 时就不建 PTE，mprotect 保持 PROT_NONE 时继续无映射。

   语义边界：
     - prot == PROT_NONE：解除映射（之后用户访问 fault，内核 copy_* 返回 EFAULT）
     - prot 非 NONE：缺页补零页；已映射的页保持原样（不做真正的只读/可执行
       细分，内核目前也没有权限位可改）
     - 地址范围必须落在 mmap 区（沿用 mmap_user_range_ok 的检查）
*/
uint64_t sys_mprotect(uint64_t addr, uint64_t len, int prot)
{
    task_t *current = task_current();
    if (!current || !current->is_user_process || current->mm->pgd == NULL)
        return (uint64_t)(int64_t)-EINVAL;
    if ((addr & (PAGE_SIZE - 1)) != 0)
        return (uint64_t)(int64_t)-EINVAL;
    if (len == 0)
        return 0;

    uint64_t size = ALIGN_UP(len, PAGE_SIZE);
    if (addr + size < addr)
        return (uint64_t)(int64_t)-EINVAL;
    if (!mmap_user_range_ok(addr, size))
        return (uint64_t)(int64_t)-ENOMEM;

    if (mmap_prot_is_none(prot)) {
        vm_unmap_user_range((uint64_t)current->mm->pgd, addr, size);
        return 0;
    }

    void *pgd = phys_to_virt((uint64_t)current->mm->pgd);
    for (uint64_t va = addr; va < addr + size; va += PAGE_SIZE) {
        if (mm_vm_get_paddr(pgd, va) != 0)
            continue;
        uint64_t pa = pmm_alloc_pages(&g_pmm, 1);
        if (pa == 0)
            return (uint64_t)(int64_t)-ENOMEM;
        memset(phys_to_virt(pa), 0, PAGE_SIZE);
        if (mm_vm_map_pages(pgd, va, pa, 1, VM_PERM_USER) != 0) {
            pmm_free_pages(&g_pmm, pa, 1);
            return (uint64_t)(int64_t)-ENOMEM;
        }
    }
    mm_vm_flush_tlb_user();
    return 0;
}

uint64_t sys_mmap(uint64_t addr, uint64_t len, int prot, int flags, int fd, uint64_t offset)
{
    /* 保护属性本身尚未实现；prot 目前只用于调试日志。 */
    (void)prot;

    task_t *current = task_current();
    if (!current->is_user_process) {
        return MMAP_FAILED;
    }

    /* ── 文件映射(ld.so 用于映射 .so 段)───────────────────── */
    if (!(flags & MAP_ANONYMOUS)) {
        if (len == 0)
            return (uint64_t)(int64_t)-EINVAL;

        int16_t fidx = -1;
        fd_obj_t *fobj = NULL;
        if (fd >= 0 && fd < (int)TASK_MAX_FD) {
            fidx = current->files->fd_table[fd];
            if (fidx >= 0 && (int)fidx < FD_POOL_SIZE)
                fobj = &g_fd_pool[fidx];
        }

        uint64_t map_addr;
        if ((flags & MAP_FIXED) != 0) {
            if (addr & (PAGE_SIZE - 1))
                return (uint64_t)(int64_t)-EINVAL;
            map_addr = addr;
        } else {
            map_addr = ALIGN_UP(shared_mmap_next(current), PAGE_SIZE);
        }
        uint64_t map_size = ALIGN_UP(len, PAGE_SIZE);

        if (!(flags & MAP_FIXED)) {
            void *pgd0 = phys_to_virt((uint64_t)current->mm->pgd);
            if (!mmap_user_range_ok(map_addr, map_size) || mm_vm_get_paddr(pgd0, map_addr) != 0) {
                uint64_t gap = mmap_find_gap(current, map_size);
                if (gap == 0) {
                    KLOG_WARN("[mmap] file gap-search failed: path=%s len=0x%llx\n", fobj ? fobj->path : "<none>",
                              map_size);
                    return (uint64_t)(int64_t)-ENOMEM;
                }
                map_addr = gap;
            }
        }

        void *pgd = phys_to_virt((uint64_t)current->mm->pgd);

        /* PROT_NONE：保留 VA 区间，不建映射（见文件头说明） */
        if (mmap_prot_is_none(prot)) {
            if ((flags & MAP_FIXED) != 0)
                vm_unmap_user_range((uint64_t)current->mm->pgd, map_addr, map_size);
            sync_shared_mmap_next(current, map_addr + map_size);
            return map_addr;
        }

#if defined(PLATFORM_K3)
        /*
           /dev/tcm：offset 是 TCM 逻辑字节偏移（必须页对齐），
           整个窗口 3 MiB。只允许 root；Phase 2 再做 per-job 配额。
        */
        if (fobj && fobj->type == FDT_VFS && fd_obj_file(fobj) && fd_obj_file(fobj)->kind == VFS_FILE_PSEUDO &&
            strcmp(fd_obj_file(fobj)->path, "/dev/tcm") == 0) {
            if (current->uid != 0)
                return (uint64_t)(int64_t)-EPERM;
            if ((offset & (PAGE_SIZE - 1)) != 0 || offset >= K3_TCM_SIZE || map_size > K3_TCM_SIZE - offset) {
                KLOG_WARN("[mmap] tcm bad range: off=0x%llx len=0x%llx\n", (unsigned long long)offset,
                          (unsigned long long)map_size);
                return (uint64_t)(int64_t)-EINVAL;
            }
            int rc = map_tcm_buf(current, pgd, map_addr, map_size, offset, flags);
            if (rc != 0)
                return (uint64_t)(int64_t)rc;
            KLOG_SYSCALL("[mmap] tcm fd=%d off=0x%llx 0x%llx-0x%llx\n", fd, (unsigned long long)offset,
                         (unsigned long long)map_addr, (unsigned long long)(map_addr + map_size));
            return map_addr;
        }
#endif

        if (fobj && fobj->ops && fobj->ops->get_phys) {
            uint64_t pa = 0;
            uint64_t size = 0;

            if (offset != 0 || fobj->ops->get_phys(fobj->priv, &pa, &size) != 0 || size == 0) {
                KLOG_WARN("[mmap] %s fd=%d invalid (offset=0x%llx)\n", fobj->ops->name, fd, (unsigned long long)offset);
                return MMAP_FAILED;
            }
            uint64_t buf_size = ALIGN_UP(size, PAGE_SIZE);
            if (map_size > buf_size) {
                KLOG_WARN("[mmap] %s fd=%d len=0x%llx exceeds size=0x%llx\n", fobj->ops->name, fd,
                          (unsigned long long)map_size, (unsigned long long)buf_size);
                return (uint64_t)(int64_t)-EINVAL;
            }

            int rc = map_contiguous_buf(current, pgd, map_addr, map_size, pa, flags, fobj->ops->name, fd,
                                        (uint64_t)(uintptr_t)fobj->priv);
            if (rc != 0)
                return (uint64_t)(int64_t)rc;

            KLOG_SYSCALL("[mmap] %s fd=%d pa=0x%llx 0x%llx-0x%llx prot=0x%x flags=0x%x\n", fobj->ops->name, fd,
                         (unsigned long long)pa, (unsigned long long)map_addr,
                         (unsigned long long)(map_addr + map_size), prot, flags);
            return map_addr;
        }

        /*
           DRM 渲染节点的假偏移：RKNPU_MEM_MAP 回一个不透明的 offset,
           用户态拿它 mmap(fd, ..., offset)。这是 DRM GEM 的老约定
           (offset 不是文件偏移, 是驱动自定义的令牌)。

           只有 offset 非 0 才走这里 —— offset 0 落回下面"不是普通文件"的
           拒绝路径, 语义不变。
        */
        if (offset != 0 && fobj && fobj->type == FDT_VFS && fd_obj_file(fobj) &&
            fd_obj_file(fobj)->kind == VFS_FILE_PSEUDO) {
            /*
               /dev/rtctl 的共享页：mmap(..., fd, worker_id << PAGE_SHIFT)。
               页面归 worker 槽位长期持有（PTE_KEEP），worker destroy 不清
               物理页，只把 magic/state 清掉；旧映射不会指向已归还 PMM 的页。
            */
            if (strcmp(fd_obj_file(fobj)->path, "/dev/rtctl") == 0) {
                if (current->uid != 0)
                    return (uint64_t)(int64_t)-EPERM;

                /*
                   offset 是页对齐的令牌：worker_id << PAGE_SHIFT。
                   musl 的 mmap()  wrapper 会先检查 offset 页对齐，非对齐值
                   连 syscall 都到不了，所以不能直接用 worker id。
                */
                if ((offset & (PAGE_SIZE - 1)) != 0)
                    return (uint64_t)(int64_t)-EINVAL;
                uint32_t wid = (uint32_t)(offset >> PAGE_SHIFT);

                uint64_t rpa = 0;
                uint64_t rsz = 0;
                int rc = rt_worker_shm_lookup(wid, &rpa, &rsz);
                if (rc < 0)
                    return (uint64_t)(int64_t)rc;
                if (map_size > rsz) {
                    KLOG_WARN("[mmap] rtctl off=0x%llx len=0x%llx exceeds page size\n", (unsigned long long)offset,
                              (unsigned long long)map_size);
                    return (uint64_t)(int64_t)-EINVAL;
                }
                rc = map_contiguous_buf(current, pgd, map_addr, map_size, rpa, flags, "rtctl", fd, offset);
                if (rc != 0)
                    return (uint64_t)(int64_t)rc;
                return map_addr;
            }

            uint64_t dpa = 0;
            uint64_t dsz = 0;
            if (rknpu_drm_mmap_lookup((void *)fd_obj_file(fobj), offset, &dpa, &dsz) == 0) {
                if (map_size > ALIGN_UP(dsz, PAGE_SIZE)) {
                    KLOG_WARN("[mmap] rknpu off=0x%llx len=0x%llx exceeds size=0x%llx\n", (unsigned long long)offset,
                              (unsigned long long)map_size, (unsigned long long)dsz);
                    return (uint64_t)(int64_t)-EINVAL;
                }
                int rc = map_contiguous_buf(current, pgd, map_addr, map_size, dpa, flags, "rknpu", fd, offset);
                if (rc != 0)
                    return (uint64_t)(int64_t)rc;
                return map_addr;
            }
        }

        if (fd < 0 || fd >= (int)TASK_MAX_FD) {
            KLOG_WARN("[mmap] file-backed: bad fd=%d\n", fd);
            return MMAP_FAILED;
        }
        if (!fobj || !vfs_file_is_regular(fd_obj_file(fobj))) {
            KLOG_WARN("[mmap] file-backed: fd %d not a regular file\n", fd);
            return MMAP_FAILED;
        }

        for (uint64_t page_off = 0; page_off < map_size; page_off += PAGE_SIZE) {
            uint64_t va = map_addr + page_off;
            uint64_t pa;

            if ((flags & MAP_FIXED) == 0 && mm_vm_get_paddr(pgd, va) != 0) {
                KLOG_WARN(
                    "[mmap] file non-fixed overlaps existing PTE: pid=%d va=0x%llx base=0x%llx size=0x%llx path=%s flags=0x%x\n",
                    current->id, va, map_addr, map_size, fobj->path, flags);
            }

            bool new_page = false;
            if ((flags & MAP_FIXED) != 0) {
                pa = mm_vm_get_paddr(pgd, va);
                if (pa == 0)
                    new_page = true;
            } else {
                new_page = true;
            }

            if (new_page) {
                pa = pmm_alloc_pages(&g_pmm, 1);
                if (pa == 0)
                    return MMAP_FAILED;

                /*
                   先 ref 再映射：ref 失败(共享页表满)时, 这次映射必须
                   在页表里留下零个 NOFREE 痕迹, 否则 unmap 找不到账本。
                */
                if ((flags & MAP_SHARED) && !shared_page_ref(pa)) {
                    KLOG_ERROR("[mmap] shared page table full: pid=%d va=0x%llx pa=0x%llx\n", current->id, va, pa);
                    pmm_free_pages(&g_pmm, pa, 1);
                    return MMAP_FAILED;
                }
                if (mm_vm_map_pages(pgd, va, pa, 1, VM_PERM_USER) != 0) {
                    if (flags & MAP_SHARED)
                        shared_page_unref(pa);
                    else
                        pmm_free_pages(&g_pmm, pa, 1);
                    return MMAP_FAILED;
                }
            }

            memset(phys_to_virt(pa), 0, PAGE_SIZE);

            /* 从文件读取对应区间的数据, 剩余已由 memset 清零 */
            uint64_t file_off = offset + page_off;
            uint64_t to_read = PAGE_SIZE;
            if (page_off + PAGE_SIZE > len)
                to_read = len - page_off;
            if (to_read > 0) {
                vfs_read_to_phys(fd_obj_file(fobj), file_off, phys_to_virt(pa), to_read);
            }

            if (flags & MAP_SHARED) {
                /*
                   新页在映射前已经 ref 过；MAP_FIXED 复用旧页时才在这里
                   补一次。ref 失败时不要改 PTE —— 旧映射保持原样。
                */
                if (!new_page && !shared_page_ref(pa)) {
                    KLOG_ERROR("[mmap] shared page table full: pid=%d va=0x%llx pa=0x%llx\n", current->id, va, pa);
                    return MMAP_FAILED;
                }
#if ARCH_RISCV64
                uint64_t *pte = rv_walk_l0_pte(pgd, va, false);
                if (pte)
                    *pte |= RV_PTE_NOFREE;
#elif ARCH_AARCH64
                memory_set_pte_nofree(pgd, va);
#elif ARCH_X86_64
                uint64_t *pte = x86_walk_pt(pgd, va, false);
                if (pte)
                    *pte |= PTE_NOFREE;
#endif
            }
        }

        sync_shared_mmap_next(current, map_addr + map_size);

        /* KLOG_SYSCALL("[mmap] file path=%s req=0x%llx 0x%llx-0x%llx prot=0x%x flags=0x%x fd=%d off=0x%llx\n",
               fobj->path, addr, map_addr, map_addr + map_size,
               prot, flags, fd, offset);
        */
        return map_addr;
    }

    if (len == 0) {
        return (uint64_t)(int64_t)-EINVAL;
    }

    uint64_t page_off = 0;
    uint64_t map_addr;
    uint64_t size;

    if ((flags & MAP_FIXED) != 0) {
        if ((addr & (PAGE_SIZE - 1)) != 0) {
            return (uint64_t)(int64_t)-EINVAL;
        }
        map_addr = addr;
        page_off = 0;
    } else {
        map_addr = ALIGN_UP(shared_mmap_next(current), PAGE_SIZE);
        page_off = 0;
    }

    size = ALIGN_UP(len + page_off, PAGE_SIZE);

    if (!(flags & MAP_FIXED)) {
        void *pgd = phys_to_virt((uint64_t)current->mm->pgd);
        if (!mmap_user_range_ok(map_addr, size) || mm_vm_get_paddr(pgd, map_addr) != 0) {
            uint64_t gap = mmap_find_gap(current, size);
            if (gap == 0) {
                KLOG_WARN("[mmap] anon gap-search failed: len=0x%llx free_pg=%llu\n", len, pmm_get_free_pages(&g_pmm));
                return (uint64_t)(int64_t)-ENOMEM;
            }
            map_addr = gap;
        }
    }

    /* KLOG_SYSCALL("[mmap] req: addr=0x%llx len=0x%llx flags=0x%x fd=%d off=0x%llx -> base=0x%llx size=0x%llx\n",
               addr, len, flags, fd, offset, map_addr, size);
    */

    /* PROT_NONE 匿名映射：只占地址区间，不分配物理页/不建 PTE */
    if (mmap_prot_is_none(prot)) {
        if ((flags & MAP_FIXED) != 0)
            vm_unmap_user_range((uint64_t)current->mm->pgd, map_addr, size);
        else
            sync_shared_mmap_next(current, map_addr + size);
        return map_addr;
    }

#if ARCH_AARCH64 || ARCH_RISCV64
    void *pgd = phys_to_virt((uint64_t)current->mm->pgd);

    for (uint64_t va = map_addr; va < map_addr + size; va += PAGE_SIZE) {
        if ((flags & MAP_FIXED) == 0 && mm_vm_get_paddr(pgd, va) != 0) {
            KLOG_WARN(
                "[mmap] anon non-fixed overlaps existing PTE: pid=%d va=0x%llx base=0x%llx size=0x%llx flags=0x%x next=0x%llx heap=0x%llx\n",
                current->id, va, map_addr, size, flags, shared_mmap_next(current), current->mm->heap_end);
        }

        if ((flags & MAP_FIXED) != 0) {
            uint64_t old_pa = mm_vm_get_paddr(pgd, va);
            if (old_pa != 0) {
                memset(phys_to_virt(old_pa), 0, PAGE_SIZE);
                continue;
            }
        }

        uint64_t pa = pmm_alloc_pages(&g_pmm, 1);
        if (pa == 0) {
            KLOG_ERROR("[mmap] Out of memory at va=0x%llx\n", va);
            return MMAP_FAILED;
        }
        memset(phys_to_virt(pa), 0, PAGE_SIZE);

        /* 先 ref 再映射：失败时页表里不能出现没有账本的 NOFREE 页。 */
        if ((flags & MAP_SHARED) && !shared_page_ref(pa)) {
            KLOG_ERROR("[mmap] shared page table full: pid=%d va=0x%llx pa=0x%llx\n", current->id, va, pa);
            pmm_free_pages(&g_pmm, pa, 1);
            return MMAP_FAILED;
        }
        if (mm_vm_map_pages(pgd, va, pa, 1, VM_PERM_USER) != 0) {
            KLOG_WARN("[mmap] map failed: va=0x%llx flags=0x%x\n", va, flags);
            if (flags & MAP_SHARED)
                shared_page_unref(pa);
            else
                pmm_free_pages(&g_pmm, pa, 1);
            return MMAP_FAILED;
        }
#if ARCH_RISCV64
        if (flags & MAP_SHARED) {
            uint64_t *pte = rv_walk_l0_pte(pgd, va, false);
            if (pte)
                *pte |= RV_PTE_NOFREE;
        }
#elif ARCH_AARCH64
        if (flags & MAP_SHARED)
            memory_set_pte_nofree(pgd, va);
#endif
    }
#elif ARCH_X86_64
    {
        void *pgd = phys_to_virt((uint64_t)current->mm->pgd);

        for (uint64_t va = map_addr; va < map_addr + size; va += PAGE_SIZE) {
            if ((flags & MAP_FIXED) == 0 && mm_vm_get_paddr(pgd, va) != 0) {
                KLOG_WARN(
                    "[mmap] anon non-fixed overlaps existing PTE: pid=%d va=0x%llx base=0x%llx size=0x%llx flags=0x%x next=0x%llx heap=0x%llx\n",
                    current->id, va, map_addr, size, flags, shared_mmap_next(current), current->mm->heap_end);
            }

            if ((flags & MAP_FIXED) != 0) {
                uint64_t old_pa = mm_vm_get_paddr(pgd, va);
                if (old_pa != 0) {
                    memset(phys_to_virt(old_pa), 0, PAGE_SIZE);
                    continue;
                }
            }

            uint64_t pa = pmm_alloc_pages(&g_pmm, 1);
            if (pa == 0) {
                KLOG_ERROR("[mmap] Out of memory at va=0x%llx\n", va);
                return MMAP_FAILED;
            }
            memset(phys_to_virt(pa), 0, PAGE_SIZE);

            /* 先 ref 再映射：失败时页表里不能出现没有账本的 NOFREE 页。 */
            if ((flags & MAP_SHARED) && !shared_page_ref(pa)) {
                KLOG_ERROR("[mmap] shared page table full: pid=%d va=0x%llx pa=0x%llx\n", current->id, va, pa);
                pmm_free_pages(&g_pmm, pa, 1);
                return MMAP_FAILED;
            }
            if (mm_vm_map_pages(pgd, va, pa, 1, VM_PERM_USER) != 0) {
                KLOG_WARN("[mmap] map failed: va=0x%llx flags=0x%x\n", va, flags);
                if (flags & MAP_SHARED)
                    shared_page_unref(pa);
                else
                    pmm_free_pages(&g_pmm, pa, 1);
                return MMAP_FAILED;
            }
            if (flags & MAP_SHARED) {
                uint64_t *pte = x86_walk_pt(pgd, va, false);
                if (pte)
                    *pte |= PTE_NOFREE;
            }
        }
    }
#endif

    sync_shared_mmap_next(current, map_addr + size);

    /* KLOG_SYSCALL("[mmap] 0x%llx - 0x%llx (len=0x%llx)\n", map_addr, map_addr + size, len); */
    return map_addr + page_off;
}

/* ── mremap ─────────────────────────────────────────────────────────
   Python/glibc 在 realloc 大块 mmap 区时会用 mremap；之前 216 落到
   default 返回 ENOSYS，pip 的构建子进程随后 SIGSEGV。

   这里实现 Linux 语义的常用子集：
     - 缩小：原地返回，必要时 unmap 尾部；
     - 扩大：优先原地扩（尾部页必须全空），否则 MAYMOVE 到新地址；
     - MREMAP_FIXED：在 new_address 建新映射，拷贝后 unmap 旧地址；
     - MREMAP_DONTUNMAP：拷贝后保留旧映射。
   新映射按匿名私有 RW 处理（Python 的 mremap 都落在这类映射上）；
   文件/共享映射的完整 VMA 语义仍未建模。
*/
#define MREMAP_MAYMOVE   1
#define MREMAP_FIXED     2
#define MREMAP_DONTUNMAP 4

static uint64_t mremap_move(task_t *current, void *pgd, uint64_t old_addr, uint64_t old_sz, uint64_t new_addr,
                            uint64_t new_sz, int flags)
{
    uint64_t map_flags = MAP_PRIVATE | MAP_ANONYMOUS;
    uint64_t target;

    if (flags & MREMAP_FIXED) {
        if (!mmap_user_range_ok(new_addr, new_sz))
            return (uint64_t)(int64_t)-EINVAL;
        /* 目标和旧映射重叠时，先 unmap 目标会把源数据拆掉 */
        if (new_addr < old_addr + old_sz && old_addr < new_addr + new_sz)
            return (uint64_t)(int64_t)-EINVAL;
        target = new_addr;
        map_flags |= MAP_FIXED;
        uint64_t urc = sys_munmap(target, new_sz);
        if ((int64_t)urc < 0)
            return urc;
    } else {
        target = 0;
    }

    uint64_t rc = sys_mmap(target, new_sz, PROT_READ_AVATAR | PROT_WRITE_AVATAR, map_flags, -1, 0);
    if ((int64_t)rc < 0)
        return rc;
    if (!(flags & MREMAP_FIXED))
        target = rc;
    else
        sync_shared_mmap_next(current, target + new_sz);

    uint64_t copy_sz = old_sz < new_sz ? old_sz : new_sz;
    for (uint64_t off = 0; off < copy_sz; off += PAGE_SIZE) {
        uint64_t opa = mm_vm_get_paddr(pgd, old_addr + off);
        uint64_t npa = mm_vm_get_paddr(pgd, target + off);
        if (opa != 0 && npa != 0)
            memcpy(phys_to_virt(npa), phys_to_virt(opa), PAGE_SIZE);
    }

    if (!(flags & MREMAP_DONTUNMAP)) {
        uint64_t urc = sys_munmap(old_addr, old_sz);
        if ((int64_t)urc < 0)
            return urc;
    }
    return target;
}

uint64_t sys_mremap(uint64_t old_addr, uint64_t old_size, uint64_t new_size, int flags, uint64_t new_addr)
{
    task_t *current = task_current();
    if (!current || !current->is_user_process || current->mm->pgd == NULL)
        return (uint64_t)(int64_t)-EINVAL;
    if ((old_addr & (PAGE_SIZE - 1)) != 0 || old_size == 0 || new_size == 0)
        return (uint64_t)(int64_t)-EINVAL;
    if ((flags & ~(MREMAP_MAYMOVE | MREMAP_FIXED | MREMAP_DONTUNMAP)) != 0)
        return (uint64_t)(int64_t)-EINVAL;
    if ((flags & MREMAP_FIXED) && !(flags & MREMAP_MAYMOVE))
        return (uint64_t)(int64_t)-EINVAL;
    if ((flags & MREMAP_DONTUNMAP) && !(flags & MREMAP_MAYMOVE))
        return (uint64_t)(int64_t)-EINVAL;

    uint64_t old_sz = ALIGN_UP(old_size, PAGE_SIZE);
    uint64_t new_sz = ALIGN_UP(new_size, PAGE_SIZE);
    if (old_addr + old_sz < old_addr || old_addr + new_sz < old_addr)
        return (uint64_t)(int64_t)-EINVAL;

    void *pgd = phys_to_virt((uint64_t)current->mm->pgd);
    bool fixed_same = (flags & MREMAP_FIXED) && new_addr == old_addr;

    if (new_sz == old_sz && !(flags & MREMAP_FIXED))
        return old_addr;

    if (new_sz <= old_sz && (!(flags & MREMAP_FIXED) || fixed_same)) {
        if (new_sz < old_sz && !(flags & MREMAP_DONTUNMAP)) {
            uint64_t rc = sys_munmap(old_addr + new_sz, old_sz - new_sz);
            if ((int64_t)rc < 0)
                return rc;
        }
        return old_addr;
    }

    if (new_sz > old_sz && (!(flags & MREMAP_FIXED) || fixed_same)) {
        if (!mmap_user_range_ok(old_addr, new_sz))
            return (uint64_t)(int64_t)-ENOMEM;
        bool tail_free = true;
        for (uint64_t va = old_addr + old_sz; va < old_addr + new_sz; va += PAGE_SIZE) {
            if (mm_vm_get_paddr(pgd, va) != 0) {
                tail_free = false;
                break;
            }
        }
        if (tail_free) {
            uint64_t rc = sys_mmap(old_addr + old_sz, new_sz - old_sz, PROT_READ_AVATAR | PROT_WRITE_AVATAR,
                                   MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if ((int64_t)rc < 0)
                return rc;
            sync_shared_mmap_next(current, old_addr + new_sz);
            return old_addr;
        }
        if (fixed_same || !(flags & MREMAP_MAYMOVE))
            return (uint64_t)(int64_t)-ENOMEM;
    }

    return mremap_move(current, pgd, old_addr, old_sz, (flags & MREMAP_FIXED) ? new_addr : 0, new_sz, flags);
}
