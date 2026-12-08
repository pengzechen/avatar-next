#define _GNU_SOURCE
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    if (argc < 4) {
        printf("usage: %s <host> <port> <path>\n", argv[0]);
        return 1;
    }
    struct addrinfo hints, *res;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(argv[1], argv[2], &hints, &res) != 0) {
        perror("getaddrinfo");
        return 1;
    }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (connect(fd, res->ai_addr, res->ai_addrlen) != 0) {
        perror("connect");
        return 1;
    }
    char req[512];
    int rl = snprintf(req, sizeof(req), "GET %s HTTP/1.0\r\nHost: %s\r\nConnection: close\r\n\r\n", argv[3], argv[1]);
    if (write(fd, req, (size_t)rl) != rl) {
        perror("write");
        return 1;
    }

    static unsigned char buf[65536];
    ssize_t n;
    int in_hdr = 1;
    unsigned long long total = 0;
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        if (in_hdr) {
            unsigned char *p = memmem(buf, (size_t)n, "\r\n\r\n", 4);
            if (p) {
                in_hdr = 0;
                total += (unsigned long long)(buf + n - (p + 4));
            }
        } else {
            total += (unsigned long long)n;
        }
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double dt = (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;
    printf("%llu bytes in %.3fs: %.2f MB/s %.1f Mbps\n", total, dt,
           (double)total / dt / 1048576.0, (double)total * 8.0 / dt / 1e6);
    close(fd);
    return 0;
}
