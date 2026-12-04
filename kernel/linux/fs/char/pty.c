/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   fs/pty.c - pseudo-terminal (PTY) implementation

   Provides /dev/ptmx (master) and /dev/pts/N (slave) pairs.
   Dropbear SSH opens ptmx, forks, child opens pts/N, exec shell.
*/
#include "linux/fs/char/pty.h"
#include "linux/fs/fd/fd_pool.h"
#include "linux/io/epoll.h"
#include "linux/syscall_internal.h"
#include "linux/signal.h"
#include "task/task.h"
#include "klog.h"
#include "string.h"
#include "fs/vfs.h"

static pty_pair_t g_ptys[PTY_MAX];

static void pty_notify_epoll(int pty_idx, bool notify_master, uint32_t events)
{
    int cap = fd_pool_capacity();
    for (int i = 0; i < cap; i++) {
        fd_obj_t *obj = &g_fd_pool[i];
        if (vfs_file_matches_pty(fd_obj_file(obj), pty_idx, notify_master))
            fd_notify_waiters(i, events);
    }
}

static uint32_t ring_read(pty_ring_t *r, void *buf, size_t count)
{
    uint8_t *dst = (uint8_t *)buf;
    uint32_t n = 0;
    while (n < count && r->count > 0) {
        dst[n++] = r->buf[r->rd % PTY_BUF_SIZE];
        r->rd++;
        r->count--;
    }
    return n;
}

static uint32_t ring_write(pty_ring_t *r, const void *buf, size_t count)
{
    const uint8_t *src = (const uint8_t *)buf;
    uint32_t n = 0;
    while (n < count && r->count < PTY_BUF_SIZE) {
        r->buf[r->wr % PTY_BUF_SIZE] = src[n++];
        r->wr++;
        r->count++;
    }
    return n;
}

int pty_match_pts_path(const char *path)
{
    if (!path)
        return -1;
    /* /dev/pts/0 .. /dev/pts/7 */
    if (path[0] == '/' && path[1] == 'd' && path[2] == 'e' && path[3] == 'v' && path[4] == '/' && path[5] == 'p' &&
        path[6] == 't' && path[7] == 's' && path[8] == '/') {
        int idx = 0;
        for (int i = 9; path[i]; i++) {
            if (path[i] < '0' || path[i] > '9')
                return -1;
            idx = idx * 10 + (path[i] - '0');
        }
        if (idx >= 0 && idx < PTY_MAX && g_ptys[idx].in_use)
            return idx;
    }
    return -1;
}

int pty_alloc_master(task_t *task)
{
    int pi = -1;
    for (int i = 0; i < PTY_MAX; i++) {
        if (!g_ptys[i].in_use) {
            pi = i;
            break;
        }
    }
    if (pi < 0)
        return -24; /* EMFILE */

    int pool = fd_pool_alloc();
    if (pool < 0)
        return -24;

    pty_pair_t *p = &g_ptys[pi];
    memset(p, 0, sizeof(*p));
    p->in_use = true;
    p->master_open = true;
    p->master_refcnt = 1;
    p->locked = true;
    p->ws_row = 24;
    p->ws_col = 80;
    p->c_lflag = 0x8A3B; /* ECHO|ECHOE|ECHOK|ECHOCTL|ECHOKE|ICANON|ISIG|IEXTEN */
    p->c_iflag = 0x0500; /* ICRNL|IXON */
    p->c_oflag = 0x0005; /* OPOST|ONLCR */
    p->c_cflag = 0x00BF; /* CS8|CREAD|HUPCL|B38400 */
    /* c_cc 默认值：VINTR/SIGINT 的信号产生依赖它（index 见 Linux asm-generic） */
    p->c_cc[0] = 0x03;  /* VINTR  = Ctrl+C */
    p->c_cc[1] = 0x1c;  /* VQUIT  = Ctrl+\ */
    p->c_cc[2] = 0x7f;  /* VERASE */
    p->c_cc[3] = 0x15;  /* VKILL  = Ctrl+U */
    p->c_cc[4] = 0x04;  /* VEOF   = Ctrl+D */
    p->c_cc[10] = 0x1a; /* VSUSP  = Ctrl+Z */

    vfs_file_t *vf = NULL;
    if (vfs_create_pty_file(pi, true, 0, "/dev/ptmx", &vf) != 0) {
        fd_pool_free(pool);
        p->in_use = false;
        return -24;
    }
    fd_obj_attach_vfs(pool, vf);

    int fd = task_alloc_fd(task, pool);
    if (fd < 0) {
        vfs_discard_unopened(vf);
        fd_pool_free(pool);
        p->in_use = false;
        return -24;
    }

    return fd;
}

int pty_open_slave(task_t *task, int pty_idx)
{
    if (pty_idx < 0 || pty_idx >= PTY_MAX)
        return -2; /* ENOENT */
    pty_pair_t *p = &g_ptys[pty_idx];
    if (!p->in_use || !p->master_open)
        return -2;
    if (p->locked && !p->slave_open)
        return -13; /* EACCES */

    int pool = fd_pool_alloc();
    if (pool < 0)
        return -24;

    char path[32];
    path[0] = '/';
    path[1] = 'd';
    path[2] = 'e';
    path[3] = 'v';
    path[4] = '/';
    path[5] = 'p';
    path[6] = 't';
    path[7] = 's';
    path[8] = '/';
    if (pty_idx < 10) {
        path[9] = (char)('0' + pty_idx);
        path[10] = '\0';
    } else {
        path[9] = (char)('0' + pty_idx / 10);
        path[10] = (char)('0' + pty_idx % 10);
        path[11] = '\0';
    }
    vfs_file_t *vf = NULL;
    if (vfs_create_pty_file(pty_idx, false, 0, path, &vf) != 0) {
        fd_pool_free(pool);
        return -24;
    }
    fd_obj_attach_vfs(pool, vf);

    int fd = task_alloc_fd(task, pool);
    if (fd < 0) {
        vfs_discard_unopened(vf);
        fd_pool_free(pool);
        return -24;
    }

    p->slave_open = true;
    p->slave_refcnt++;
    if (task)
        p->slave_pgid = task->pgid;
    return fd;
}

int pty_master_read(int pty_idx, void *buf, size_t count, bool nonblock)
{
    if (pty_idx < 0 || pty_idx >= PTY_MAX)
        return -9;
    pty_pair_t *p = &g_ptys[pty_idx];

    while (p->s2m.count == 0) {
        if (!p->slave_open)
            return 0;
        if (nonblock)
            return -EAGAIN;
        p->blocked_master = task_current();
        task_block(NULL);
        p->blocked_master = NULL;
    }

    uint32_t n = ring_read(&p->s2m, buf, count);
    if (p->blocked_slave) {
        task_t *t = p->blocked_slave;
        p->blocked_slave = NULL;
        task_unblock(t);
    }
    pty_notify_epoll(pty_idx, false, EPOLLOUT);
    return (int)n;
}

static void pty_signal_fg(pty_pair_t *p, int sig)
{
    uint32_t pg = p->fg_pgid ? p->fg_pgid : p->slave_pgid;
    if (pg)
        task_send_signal_to_pgid(pg, sig);
}

int pty_master_write(int pty_idx, const void *buf, size_t count, bool nonblock)
{
    if (pty_idx < 0 || pty_idx >= PTY_MAX)
        return -9;
    pty_pair_t *p = &g_ptys[pty_idx];

    const uint8_t *src = (const uint8_t *)buf;
    bool icrnl = (p->c_iflag & 0x0100) != 0;
    bool isig = (p->c_lflag & 0x0001) != 0; /* ISIG */
    uint8_t vintr = p->c_cc[0] ? p->c_cc[0] : 0x03;
    uint8_t vquit = p->c_cc[1];
    uint8_t vsusp = p->c_cc[10];
    size_t total = 0;

    while (total < count) {
        while (total < count && p->m2s.count < PTY_BUF_SIZE) {
            uint8_t c = src[total];

            /*
               SSH/PTY 的 Ctrl+C 走 master→slave 方向；内核必须像串口 tty 一样
               把它翻译成前台进程组的 SIGINT，而不是当成普通字节交给 ping 的
               read()（否则 ping 永远读不到 0x03，Ctrl+C 看起来毫无反应）。
            */
            if (isig) {
                if (c == vintr) {
                    pty_signal_fg(p, SIGINT);
                    total++;
                    continue;
                }
                if (vquit && c == vquit) {
                    pty_signal_fg(p, SIGQUIT);
                    total++;
                    continue;
                }
                if (vsusp && c == vsusp) {
                    pty_signal_fg(p, SIGTSTP);
                    total++;
                    continue;
                }
            }

            if (icrnl && c == '\r')
                c = '\n';
            p->m2s.buf[p->m2s.wr % PTY_BUF_SIZE] = c;
            p->m2s.wr++;
            p->m2s.count++;
            total++;
        }

        if (p->blocked_slave) {
            task_t *t = p->blocked_slave;
            p->blocked_slave = NULL;
            task_unblock(t);
        }
        pty_notify_epoll(pty_idx, false, EPOLLIN);

        if (total < count) {
            if (!p->slave_open)
                return total > 0 ? (int)total : -32;
            if (nonblock)
                return total > 0 ? (int)total : -EAGAIN;
            p->blocked_master = task_current();
            task_block(NULL);
            p->blocked_master = NULL;
        }
    }
    return (int)total;
}

int pty_slave_read(int pty_idx, void *buf, size_t count, bool nonblock)
{
    if (pty_idx < 0 || pty_idx >= PTY_MAX)
        return -9;
    pty_pair_t *p = &g_ptys[pty_idx];

    while (p->m2s.count == 0) {
        if (!p->master_open)
            return 0;
        if (nonblock)
            return -EAGAIN;
        p->blocked_slave = task_current();
        task_block(NULL);
        p->blocked_slave = NULL;
    }

    uint32_t n = ring_read(&p->m2s, buf, count);
    if (p->blocked_master) {
        task_t *t = p->blocked_master;
        p->blocked_master = NULL;
        task_unblock(t);
    }
    pty_notify_epoll(pty_idx, true, EPOLLOUT);
    return (int)n;
}

int pty_slave_write(int pty_idx, const void *buf, size_t count, bool nonblock)
{
    if (pty_idx < 0 || pty_idx >= PTY_MAX)
        return -9;
    pty_pair_t *p = &g_ptys[pty_idx];

    const uint8_t *src = (const uint8_t *)buf;
    bool onlcr = (p->c_oflag & 0x0001) && (p->c_oflag & 0x0004);
    size_t si = 0;

    while (si < count) {
        if (onlcr) {
            while (si < count && p->s2m.count < PTY_BUF_SIZE) {
                uint8_t c = src[si];
                if (c == '\n') {
                    if (p->s2m.count + 2 > PTY_BUF_SIZE)
                        break;
                    p->s2m.buf[p->s2m.wr % PTY_BUF_SIZE] = '\r';
                    p->s2m.wr++;
                    p->s2m.count++;
                }
                p->s2m.buf[p->s2m.wr % PTY_BUF_SIZE] = c;
                p->s2m.wr++;
                p->s2m.count++;
                si++;
            }
        } else {
            uint32_t n = ring_write(&p->s2m, src + si, count - si);
            si += n;
        }

        if (p->blocked_master) {
            task_t *t = p->blocked_master;
            p->blocked_master = NULL;
            task_unblock(t);
        }
        pty_notify_epoll(pty_idx, true, EPOLLIN);

        if (si < count) {
            if (!p->master_open)
                return si > 0 ? (int)si : -32;
            if (nonblock)
                return si > 0 ? (int)si : -EAGAIN;
            p->blocked_slave = task_current();
            task_block(NULL);
            p->blocked_slave = NULL;
        }
    }
    return (int)count;
}

void pty_close_master(int pty_idx)
{
    if (pty_idx < 0 || pty_idx >= PTY_MAX)
        return;
    pty_pair_t *p = &g_ptys[pty_idx];
    if (p->master_refcnt > 0)
        p->master_refcnt--;
    if (p->master_refcnt == 0) {
        p->master_open = false;
        if (p->blocked_slave) {
            task_t *t = p->blocked_slave;
            p->blocked_slave = NULL;
            task_unblock(t);
        }
        pty_notify_epoll(pty_idx, false, EPOLLHUP);
        if (!p->slave_open)
            p->in_use = false;
    }
}

void pty_ref_master(int pty_idx)
{
    if (pty_idx < 0 || pty_idx >= PTY_MAX)
        return;
    g_ptys[pty_idx].master_refcnt++;
}

void pty_ref_slave(int pty_idx)
{
    if (pty_idx < 0 || pty_idx >= PTY_MAX)
        return;
    g_ptys[pty_idx].slave_refcnt++;
}

void pty_close_slave(int pty_idx)
{
    if (pty_idx < 0 || pty_idx >= PTY_MAX)
        return;
    pty_pair_t *p = &g_ptys[pty_idx];
    if (p->slave_refcnt > 0)
        p->slave_refcnt--;
    if (p->slave_refcnt == 0) {
        p->slave_open = false;
        if (p->blocked_master) {
            task_t *t = p->blocked_master;
            p->blocked_master = NULL;
            task_unblock(t);
        }
        pty_notify_epoll(pty_idx, true, EPOLLHUP);
        if (!p->master_open)
            p->in_use = false;
    }
}

/*
   注意：下面所有 argp 都是【用户指针】, 必须经 copy_to/from_user_bytes
   访问。以前是裸解引用(`*(uint32_t *)argp = ...`), 用户传非法地址
   (例如 ioctl(fd, TIOCGPTN, (void*)-1))就会让内核态写坏地址 → #PF →
   异常处理死循环 → 整机挂死。copy_*_bytes 内部用 user_range_ok() 校验。
*/
int pty_ioctl(int pty_idx, bool is_master, uint32_t req, void *argp)
{
    (void)is_master;
    if (pty_idx < 0 || pty_idx >= PTY_MAX)
        return -9;
    pty_pair_t *p = &g_ptys[pty_idx];

    switch (req) {
    case TIOCGPTN: {
        uint32_t n = (uint32_t)pty_idx;
        if (!argp)
            return -14;
        return (copy_to_user_bytes(&n, argp, sizeof(n)) < 0) ? -14 : 0;
    }
    case TIOCSPTLCK: {
        int lock;
        if (!argp)
            return -14;
        if (copy_from_user_bytes(argp, &lock, sizeof(lock)) < 0)
            return -14;
        p->locked = lock ? true : false;
        return 0;
    }
    case TCGETS: {
        struct kernel_termios t;
        if (!argp)
            return -14;
        t.c_iflag = p->c_iflag;
        t.c_oflag = p->c_oflag;
        t.c_cflag = p->c_cflag;
        t.c_lflag = p->c_lflag;
        t.c_line = 0;
        memcpy(t.c_cc, p->c_cc, sizeof(p->c_cc));
        return (copy_to_user_bytes(&t, argp, sizeof(t)) < 0) ? -14 : 0;
    }
    case TCSETS:
    case TCSETSW:
    case TCSETSF: {
        struct kernel_termios t;
        if (!argp)
            return -14;
        if (copy_from_user_bytes(argp, &t, sizeof(t)) < 0)
            return -14;
        p->c_iflag = t.c_iflag;
        p->c_oflag = t.c_oflag;
        p->c_cflag = t.c_cflag;
        p->c_lflag = t.c_lflag;
        memcpy(p->c_cc, t.c_cc, sizeof(p->c_cc));
        return 0;
    }
    case TIOCGWINSZ: {
        struct kernel_winsize ws;
        if (!argp)
            return -14;
        ws.ws_row = p->ws_row;
        ws.ws_col = p->ws_col;
        ws.ws_xpixel = p->ws_xpixel;
        ws.ws_ypixel = p->ws_ypixel;
        return (copy_to_user_bytes(&ws, argp, sizeof(ws)) < 0) ? -14 : 0;
    }
    case TIOCSWINSZ: {
        struct kernel_winsize ws;
        if (!argp)
            return -14;
        if (copy_from_user_bytes(argp, &ws, sizeof(ws)) < 0)
            return -14;
        p->ws_row = ws.ws_row;
        p->ws_col = ws.ws_col;
        p->ws_xpixel = ws.ws_xpixel;
        p->ws_ypixel = ws.ws_ypixel;
        return 0;
    }
    case TIOCGPGRP: {
        int pg = (int)p->fg_pgid;
        if (!argp)
            return -14;
        return (copy_to_user_bytes(&pg, argp, sizeof(pg)) < 0) ? -14 : 0;
    }
    case TIOCSPGRP: {
        int pg;
        if (!argp)
            return -14;
        if (copy_from_user_bytes(argp, &pg, sizeof(pg)) < 0)
            return -14;
        p->fg_pgid = (uint32_t)pg;
        return 0;
    }
    case TIOCSCTTY: {
        task_t *cur = task_current();
        if (cur && !is_master)
            cur->ctty_pty_idx = (int16_t)pty_idx;
        if (cur && p->fg_pgid == 0)
            p->fg_pgid = cur->pgid;
        return 0;
    }
    case TIOCNOTTY: {
        task_t *cur = task_current();
        if (cur)
            cur->ctty_pty_idx = -1;
    }
        return 0;
    default:
        return -25; /* ENOTTY */
    }
}

bool pty_poll_readable_master(int pty_idx)
{
    if (pty_idx < 0 || pty_idx >= PTY_MAX)
        return false;
    return g_ptys[pty_idx].s2m.count > 0 || !g_ptys[pty_idx].slave_open;
}

bool pty_poll_readable_slave(int pty_idx)
{
    if (pty_idx < 0 || pty_idx >= PTY_MAX)
        return false;
    return g_ptys[pty_idx].m2s.count > 0 || !g_ptys[pty_idx].master_open;
}

bool pty_poll_writable(int pty_idx)
{
    (void)pty_idx;
    return true;
}
