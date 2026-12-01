/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   apps/c/tcm_probe.c — K3 TCM 映射/可访问性探针（Phase 1）

   TCM 的 DT 归属是 A100 cpu8–15；主线程在 X100 上 pin cpu8 会被
   class/affinity 校验拒绝（板子上第一次跑就是 "pin cpu8: No error
   information"）。所以这里改成：

     1. mmap /dev/tcm（3 MiB 逻辑连续窗口）；
     2. /proc/set_ai_thread 标记 AI；
     3. 创建 8 个 worker（继承 A100 class），分别钉 cpu8..15；
     4. 每个 worker 只写/读自己 block（block i ↔ cpu8+i）；
     5. 主线程不碰 TCM，只 join/打印。

   跑法（root）：/bin/tcm-probe
*/

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#define K3_TCM_BLOCK_SIZE 0x60000UL
#define K3_TCM_BLOCK_NUM  8U
#define K3_TCM_SIZE       (K3_TCM_BLOCK_SIZE * K3_TCM_BLOCK_NUM)

#define TCM_IOC_INFO  0x80086307UL
#define TCM_IOC_BLOCK 0xC0086309UL

struct tcm_info {
    uint64_t base;
    uint64_t block_size;
    uint64_t block_num;
};

struct tcm_block_info {
    uint32_t block_id;
    uint32_t reserved;
    uint64_t phys;
    uint64_t size;
    uint64_t cpu_mask;
};

static int mark_ai(void)
{
    int fd = open("/proc/set_ai_thread", O_WRONLY);
    int rc;

    if (fd < 0)
        return -1;
    rc = (int)write(fd, "1", 1);
    close(fd);
    return rc == 1 ? 0 : -2;
}

static int getcpu(void)
{
    unsigned cpu = 0;

    if (syscall(SYS_getcpu, &cpu, NULL, NULL) != 0)
        return -1;
    return (int)cpu;
}

static int pin_cpu(int cpu)
{
    cpu_set_t set;

    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    int rc = sched_setaffinity(0, sizeof(set), &set);
    if (rc == 0)
        usleep(20000); /* 阻塞再唤醒，让调度器按新 cpu_affinity 入队 */
    return rc;
}

struct worker_arg {
    unsigned char *base;
    int block;
    int cpu;
    int ok;
    int pin_rc;
    int pin_err;
    int actual_cpu;
};

static void *worker(void *p)
{
    struct worker_arg *a = (struct worker_arg *)p;
    volatile uint32_t *w;
    uint32_t magic0, magic1;
    size_t words;

    a->pin_rc = pin_cpu(a->cpu);
    a->pin_err = errno;
    if (a->pin_rc != 0) {
        /* 如果 worker 没有继承 AI class，自己再标一次 */
        (void)mark_ai();
        a->pin_rc = pin_cpu(a->cpu);
        a->pin_err = errno;
    }
    if (a->pin_rc != 0)
        return NULL;

    a->actual_cpu = getcpu();
    if (a->actual_cpu != a->cpu) {
        a->ok = 0;
        return NULL;
    }

    w = (volatile uint32_t *)(a->base + (size_t)a->block * K3_TCM_BLOCK_SIZE);
    magic0 = 0x5a5a0000U | (uint32_t)a->block;
    magic1 = 0xa5a50000U | (uint32_t)a->block;
    words = K3_TCM_BLOCK_SIZE / sizeof(uint32_t);

    w[0] = magic0;
    w[words / 2] = magic0 ^ 0xffffffffU;
    w[words - 1] = magic1;
    __sync_synchronize();

    a->ok = (w[0] == magic0 && w[words / 2] == (magic0 ^ 0xffffffffU) && w[words - 1] == magic1);
    return NULL;
}

int main(void)
{
    struct tcm_info info;
    struct tcm_block_info bi;
    struct worker_arg args[K3_TCM_BLOCK_NUM];
    pthread_t th[K3_TCM_BLOCK_NUM];
    unsigned char *base;
    int fd;
    int i;
    int ok = 0;
    int created = 0;

    if (geteuid() != 0) {
        printf("tcm-probe: must run as root\n");
        return 1;
    }

    fd = open("/dev/tcm", O_RDWR);
    if (fd < 0) {
        printf("tcm-probe: open /dev/tcm: %s\n", strerror(errno));
        return 1;
    }

    memset(&info, 0, sizeof(info));
    if (ioctl(fd, TCM_IOC_INFO, &info) != 0) {
        printf("tcm-probe: TCM_IOC_INFO: %s\n", strerror(errno));
        close(fd);
        return 1;
    }

    printf("tcm: info base=0x%llx block_size=0x%llx block_num=%llu\n",
           (unsigned long long)info.base, (unsigned long long)info.block_size,
           (unsigned long long)info.block_num);

    if (info.block_size != K3_TCM_BLOCK_SIZE || info.block_num != K3_TCM_BLOCK_NUM) {
        printf("tcm-probe: unexpected layout\n");
        close(fd);
        return 1;
    }

    for (i = 0; i < (int)K3_TCM_BLOCK_NUM; i++) {
        memset(&bi, 0, sizeof(bi));
        bi.block_id = (uint32_t)i;
        if (ioctl(fd, TCM_IOC_BLOCK, &bi) != 0) {
            printf("tcm-probe: TCM_IOC_BLOCK(%d): %s\n", i, strerror(errno));
            close(fd);
            return 1;
        }
        printf("tcm: block%d phys=0x%llx size=0x%llx cpu_mask=0x%llx\n", i,
               (unsigned long long)bi.phys, (unsigned long long)bi.size,
               (unsigned long long)bi.cpu_mask);
    }

    base = mmap(NULL, K3_TCM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (base == MAP_FAILED) {
        printf("tcm-probe: mmap: %s\n", strerror(errno));
        close(fd);
        return 1;
    }
    printf("tcm: mmap 0x%lx bytes at %p\n", (unsigned long)K3_TCM_SIZE, (void *)base);

    if (mark_ai() != 0) {
        printf("tcm-probe: mark AI failed\n");
        munmap(base, K3_TCM_SIZE);
        close(fd);
        return 1;
    }

    memset(args, 0, sizeof(args));
    for (i = 0; i < (int)K3_TCM_BLOCK_NUM; i++) {
        args[i].base = base;
        args[i].block = i;
        args[i].cpu = 8 + i;
        if (pthread_create(&th[i], NULL, worker, &args[i]) != 0) {
            printf("tcm-probe: pthread_create block%d failed: %s\n", i, strerror(errno));
            break;
        }
        created++;
    }

    for (i = 0; i < created; i++)
        pthread_join(th[i], NULL);

    for (i = 0; i < (int)K3_TCM_BLOCK_NUM; i++) {
        if (args[i].pin_rc != 0)
            printf("tcm: block%d cpu%d pin failed rc=%d errno=%d (%s)\n", i, 8 + i,
                   args[i].pin_rc, args[i].pin_err, strerror(args[i].pin_err));
        printf("tcm: block%d (want cpu%d, actual cpu%d) %s\n", i, 8 + i, args[i].actual_cpu,
               args[i].ok ? "OK" : "FAIL");
        if (args[i].ok)
            ok++;
    }

    printf("tcm: %s %d/%u blocks\n", ok == (int)K3_TCM_BLOCK_NUM ? "PASS" : "FAIL", ok,
           K3_TCM_BLOCK_NUM);

    munmap(base, K3_TCM_SIZE);
    close(fd);
    return ok == (int)K3_TCM_BLOCK_NUM ? 0 : 1;
}
