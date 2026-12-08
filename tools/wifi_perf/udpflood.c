#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>

int main(int argc, char **argv)
{
    if (argc < 5) {
        printf("usage: %s <ip> <port> <seconds> <size> [pps]\n", argv[0]);
        return 1;
    }
    const char *ip = argv[1];
    int port = atoi(argv[2]);
    int secs = atoi(argv[3]);
    int size = atoi(argv[4]);
    int pps = (argc > 5) ? atoi(argv[5]) : 0;
    struct timespec interval;
    if (pps > 0) {
        interval.tv_sec = 0;
        interval.tv_nsec = 1000000000L / pps;
    }
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) { perror("socket"); return 1; }
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons((unsigned short)port);
    inet_pton(AF_INET, ip, &a.sin_addr);
    char *buf = malloc((size_t)size);
    memset(buf, 0x41, (size_t)size);
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    unsigned long long pkts = 0, bytes = 0;
    for (;;) {
        if ((pkts & 0x3f) == 0) {
            clock_gettime(CLOCK_MONOTONIC, &t1);
            if (t1.tv_sec - t0.tv_sec >= secs) break;
        }
        ssize_t n = sendto(fd, buf, (size_t)size, 0, (struct sockaddr *)&a, sizeof(a));
        if (n > 0) { pkts++; bytes += (unsigned long long)n; }
        if (pps > 0)
            nanosleep(&interval, NULL);
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double dt = (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;
    printf("sent %llu pkts %llu bytes in %.2fs: %.2f MB/s %.1f Mbps %.0f pps\n",
           pkts, bytes, dt, (double)bytes / dt / 1048576.0, (double)bytes * 8.0 / dt / 1e6,
           (double)pkts / dt);
    return 0;
}
