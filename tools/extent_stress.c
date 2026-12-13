#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <sys/stat.h>

#define FILES 8
#define BLK 4096
#define DIR "/extent_test"

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

int main(int argc, char **argv)
{
    int rounds = (argc > 1) ? atoi(argv[1]) : 1400;
    int mode = (argc > 2) ? atoi(argv[2]) : 2; /* 0=only writes 1=+truncate 2=full mixed */
    int fds[FILES];
    char buf[BLK];
    char path[128];

    memset(buf, 0x5a, sizeof(buf));
    mkdir(DIR, 0777);

    for (int f = 0; f < FILES; f++) {
        snprintf(path, sizeof(path), DIR "/f%d", f);
        fds[f] = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
        if (fds[f] < 0) {
            perror(path);
            return 1;
        }
    }

    double t0 = now_ms();
    for (int r = 0; r < rounds; r++) {
        for (int f = 0; f < FILES; f++) {
            ssize_t n = pwrite(fds[f], buf, BLK, (off_t)r * BLK);
            if (n != BLK) {
                fprintf(stderr, "pwrite f%d r%d: %zd (%s)\n", f, r, n, strerror(errno));
                return 1;
            }
        }
        if ((r + 1) % 200 == 0) {
            double dt = now_ms() - t0;
            printf("round %d/%d  %.0f ms  (%.2f MB written)\n", r + 1, rounds, dt,
                   (double)(r + 1) * FILES * BLK / 1024.0 / 1024.0);
        }
    }
    double t1 = now_ms();
    printf("phase1: %d rounds, %d x 4K writes, %.0f ms\n", rounds, rounds * FILES, t1 - t0);

    if (mode >= 1) {
    /* mixed ops: truncate/unlink/rename/rewrite/append */
    ftruncate(fds[0], 0);
    }
    if (mode >= 2) {
    ftruncate(fds[1], (off_t)(rounds / 2) * BLK);
    for (int i = 0; i < 200; i++)
        pwrite(fds[2], buf, BLK, (off_t)(rounds + i) * BLK);
    close(fds[3]);
    snprintf(path, sizeof(path), DIR "/f3");
    unlink(path);
    close(fds[3]);

    close(fds[4]);
    snprintf(path, sizeof(path), DIR "/f4");
    char newpath[128];
    snprintf(newpath, sizeof(newpath), DIR "/f4_renamed");
    rename(path, newpath);

    pwrite(fds[5], buf, BLK, (off_t)(rounds / 2) * BLK);
    ftruncate(fds[6], 3 * BLK);
    for (int i = 0; i < 50; i++)
        pwrite(fds[6], buf, BLK, (off_t)(3 + i) * BLK);

    for (int f = 0; f < FILES; f++) {
        if (f == 3) continue;
        fsync(fds[f]);
        close(fds[f]);
    }

    }
    printf("phase2: mode=%d done\n", mode);
    printf("DONE rounds=%d\n", rounds);
    return 0;
}
