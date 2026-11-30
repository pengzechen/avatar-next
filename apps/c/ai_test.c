/*
   SPDX-License-Identifier: MIT

   ai-test — 执行类（/proc/set_ai_thread）验证。

   模型：主线程写 /proc/set_ai_thread 标记为 A100；之后 fork 出来的
   worker 在创建时按 class 落到 A100（8–15），运行中的任务不迁移。
   worker 只继承，不需要自己再标记。

   用法：ai-test [ncpu] [stress]
*/

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static int cur_cpu(void)
{
    unsigned cpu = 0;

    syscall(SYS_getcpu, &cpu, NULL, NULL);
    return (int)cpu;
}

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

static int in_range(int c, int lo, int hi)
{
    return c >= lo && c <= hi;
}

static int worker(const char *name, int ncpu, int iters)
{
    int bad = 0;
    int lo = (ncpu >= 16) ? 8 : 0;
    int hi = (ncpu >= 16) ? 15 : ncpu - 1;

    printf("  [%s] start cpu=%d (expect %d..%d)\n", name, cur_cpu(), lo, hi);
    fflush(stdout);

    for (int i = 0; i < iters; i++) {
        int c = cur_cpu();

        if (!in_range(c, lo, hi))
            bad++;
        if ((i % 25) == 0) {
            printf("  [%s] iter=%d cpu=%d bad=%d\n", name, i, c, bad);
            fflush(stdout);
        }
        usleep(200);
    }

    printf("  [%s] done cpu=%d bad=%d\n", name, cur_cpu(), bad);
    fflush(stdout);
    return bad ? 1 : 0;
}

int main(int argc, char **argv)
{
    int ncpu = 16;
    int stress = 0;
    int fail = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "stress") == 0)
            stress = 1;
        else
            ncpu = atoi(argv[i]);
    }

    printf("ai-test: ncpu=%d mode=%s\n", ncpu, stress ? "stress" : "single");
    fflush(stdout);

    printf("ai-test: parent cpu=%d, marking as AI...\n", cur_cpu());
    fflush(stdout);
    if (mark_ai() != 0) {
        printf("ai-test: mark failed errno=%d\n", errno);
        return 1;
    }

    {
        int nworkers = stress ? 4 : 1;
        pid_t pids[4];

        for (int i = 0; i < nworkers; i++) {
            char name[16];

            snprintf(name, sizeof(name), "ai%d", i);
            printf("ai-test: forking %s\n", name);
            fflush(stdout);
            pids[i] = fork();
            if (pids[i] == 0)
                _exit(worker(name, ncpu, stress ? 60 : 100));
        }

        for (int i = 0; i < nworkers; i++) {
            int st = 0;
            int code = 99;

            if (pids[i] > 0 && waitpid(pids[i], &st, 0) == pids[i])
                code = WIFEXITED(st) ? WEXITSTATUS(st) : 98;
            printf("ai-test: worker%d %s (exit=%d)\n", i, code == 0 ? "PASS" : "FAIL", code);
            if (code != 0)
                fail = 1;
        }
    }

    /* 父进程不应被迁移：标记后它仍在原来的类（X100）上 */
    printf("ai-test: parent cpu=%d (should stay in X100 range)\n", cur_cpu());
    printf("ai-test: %s\n", fail ? "FAIL" : "PASS");
    return fail;
}
