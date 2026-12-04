/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   net/ksocket.c - kernel socket layer over lwIP raw API

   Provides blocking socket semantics.

   SMP 约束（2026-12 修 SSH 卡死时补的，别退回）：
     - lwIP 是 NO_SYS=1 构建，raw API 不是线程安全的。所有 lwIP 调用
       （包括 pbuf、tcp_ 系列、udp_ 系列）都必须持有 net_core_lock()。
     - ksock 的字段（recv 队列、accept 队列、state）也由同一把锁保护；
       lwIP 回调在 net_poll 任务里执行，那里已经持锁。
     - 等待 recv/send/accept 条件时不能持锁睡眠：ksock_wait() 先
       net_core_unlock()，sched_schedule() 醒来后再拿回来。
     - 旧代码是 `sk->blocked_task = current; task_block(NULL);`，在
       “发布 blocked_task” 和 “task_block 把 state 置 BLOCKED” 之间有
       一个窗口：另一个 CPU 的收包回调正好在窗口里调用 task_unblock，
       sched_unblock 看到 state 还不是 BLOCKED 就直接返回，唤醒丢失，
       任务永久睡死。SMP=4 下 SSH 卡在 EXT_INFO 之后就是这个。
*/
#include "linux/net/ksocket.h"
#include "linux/net/netlink.h"
#include "linux/fs/fd/fd_pool.h"
#include "linux/io/epoll.h"
#include "task/sched.h"
#include "task/task.h"
#include "linux/signal.h"
#include "net/net.h"
#include "klog.h"
#include "string.h"
#include "fs/vfs.h"

#include "lwip/tcp.h"
#include "lwip/udp.h"
#include "lwip/raw.h"
#include "lwip/ip.h"
#include "lwip/ip_addr.h"

#define KSOCK_IPPROTO_TCP 6
#define KSOCK_TCP_NODELAY 1

/* socket(AF_INET, SOCK_RAW, proto) 只放行 ICMP；IPPROTO/IP_TTL 供 setsockopt 用 */
#define KSOCK_SOCK_RAW        3
#define KSOCK_IPPROTO_ICMP    1
#define KSOCK_IPPROTO_IP      0
#define KSOCK_IP_TTL          2
#define KSOCK_ICMP_ECHO_REPLY 0
#define KSOCK_SOL_SOCKET      1
#define KSOCK_SO_REUSEADDR    2

/* ── socket pool ─────────────────────────────────────────────── */

typedef struct ksock {
    ksock_state_t state;
    ksock_proto_t proto;

    struct tcp_pcb *tcp_pcb;
    struct udp_pcb *udp_pcb;
    struct raw_pcb *raw_pcb;
    netlink_sock_t nl;

    /* recv queue: chain of pbufs */
    struct pbuf *recv_head;
    struct pbuf *recv_tail;
    uint32_t recv_count;
    uint16_t recv_offset;
    bool recv_eof;

    /* accept queue (listening sockets): stores ksock indices */
    int accept_queue[KSOCK_BACKLOG_MAX];
    int accept_head;
    int accept_tail;
    int accept_count;

    /* UDP recvfrom: source address of last received packet */
    uint32_t udp_recv_addr;
    uint16_t udp_recv_port;

    /*
       raw socket 接收队列：一包一个**拍平**的 pbuf（p->next 不参与排队）。
       与 TCP/UDP 共用的 recv_head 链不同，这里必须保留"每个包的边界"，
       因为 raw recvfrom 返回的是 IP 头 + payload，不能把两个包拼在一起。
    */
    struct pbuf *raw_q[KSOCK_RECV_QMAX];
    uint32_t raw_q_src[KSOCK_RECV_QMAX];
    uint16_t raw_q_head;
    uint16_t raw_q_count;

    /* local/remote address */
    uint32_t local_addr;
    uint16_t local_port;
    uint32_t remote_addr;
    uint16_t remote_port;

    /* blocking */
    struct task *blocked_task;

    /* error from lwIP callback */
    int last_err;

    int refcount;
} ksock_t;

static ksock_t g_ksocks[KSOCK_MAX];

void ksock_ref(int si)
{
    if (si >= 0 && si < KSOCK_MAX && g_ksocks[si].state != KSOCK_FREE)
        g_ksocks[si].refcount++;
}

static int ksock_alloc(void)
{
    for (int i = 0; i < KSOCK_MAX; i++) {
        if (g_ksocks[i].state == KSOCK_FREE)
            return i;
    }
    return -1;
}

static ksock_t *ksock_get(int si)
{
    if (si < 0 || si >= KSOCK_MAX)
        return NULL;
    if (g_ksocks[si].state == KSOCK_FREE)
        return NULL;
    return &g_ksocks[si];
}

static void ksock_unblock(ksock_t *sk)
{
    /* 调用者必须持有 net_core_lock()：回调都在 net_poll 里跑。 */
    if (sk->blocked_task) {
        task_t *t = sk->blocked_task;
        sk->blocked_task = NULL;
        task_unblock(t);
    }
}

/*
   ksock_wait - 在 ksock 条件上睡眠（调用者持有 net_core_lock）

   先把 state 置 BLOCKED、再发布 blocked_task，然后才放锁；
   唤醒方（lwIP 回调）在 net_core_lock 下看到 blocked_task 时，
   sched_unblock() 一定能看到 BLOCKED/on_cpu 并补 wake_pending。
   这一点是旧代码丢唤醒的根因：旧顺序正好相反。
*/
static bool ksock_wait(ksock_t *sk)
{
    task_t *cur = task_current();
    if (!cur)
        return false;

    cur->state = TASK_BLOCKED;
    sk->blocked_task = cur;

    /*
       信号（Ctrl+C 的 SIGINT、busybox ping 每秒重发用的 SIGALRM）必须能把
       阻塞的 recv/send/accept 打断成 EINTR。task_send_signal() 只在看到
       state==TASK_BLOCKED 时才唤醒；如果信号正好落在“置 BLOCKED 之前”，
       它不会醒我们。这里补一次 self-unblock（on_cpu 时只会置 wake_pending），
       然后照常走 sched_schedule 让状态收敛，不要手改 state —— 那会和并发
       唤醒留下的 wake_pending 打架。
    */
    if (task_signal_pending_effective(cur))
        task_unblock(cur);

    net_core_unlock();
    sched_schedule();
    net_core_lock();

    sk->blocked_task = NULL;
    return task_signal_pending_effective(cur);
}

static void ksock_notify_epoll(int si, uint32_t events)
{
    for (int i = 0; i < FD_POOL_SIZE; i++) {
        if (vfs_file_matches_socket(fd_obj_file(&g_fd_pool[i]), si))
            fd_notify_waiters(i, events);
    }
}

/* ── lwIP TCP callbacks ──────────────────────────────────────── */

static err_t ksock_tcp_recv_cb(void *arg, struct tcp_pcb *tpcb, struct pbuf *p, err_t err);
static err_t ksock_tcp_accept_cb(void *arg, struct tcp_pcb *newpcb, err_t err);
static err_t ksock_tcp_connected_cb(void *arg, struct tcp_pcb *tpcb, err_t err);
static void ksock_tcp_err_cb(void *arg, err_t err);
static err_t ksock_tcp_sent_cb(void *arg, struct tcp_pcb *tpcb, u16_t len);

/* 内部实现都假设已经持有 net_core_lock()；公开 API 只负责加锁/解锁。
   这样 ksock_wait() 永远在锁深度 1 上释放锁，不会出现“只解开一层、
   还留着一层”导致睡死的情况（sendto/recvfrom 会转调 send/recv）。 */
static int ksock_send_locked(int si, const void *buf, size_t len, int flags);
static int ksock_recv_locked(int si, void *buf, size_t len, int flags);
static int ksock_sendto_locked(int si, const void *buf, size_t len, int flags, uint32_t addr, uint16_t port);
static int ksock_recvfrom_locked(int si, void *buf, size_t len, int flags, uint32_t *out_addr, uint16_t *out_port);

static err_t ksock_tcp_recv_cb(void *arg, struct tcp_pcb *tpcb, struct pbuf *p, err_t err)
{
    (void)tpcb;
    ksock_t *sk = (ksock_t *)arg;
    if (!sk)
        return ERR_VAL;

    if (err != ERR_OK) {
        if (p)
            pbuf_free(p);
        sk->last_err = -5; /* EIO */
        ksock_unblock(sk);
        ksock_notify_epoll((int)(sk - g_ksocks), EPOLLERR);
        return ERR_OK;
    }

    if (!p) {
        sk->recv_eof = true;
        ksock_unblock(sk);
        ksock_notify_epoll((int)(sk - g_ksocks), EPOLLHUP | EPOLLIN);
        return ERR_OK;
    }

    if (sk->recv_count >= KSOCK_RECV_QMAX) {
        return ERR_MEM;
    }

    KLOG_SYSCALL("[tcp_recv_cb] si=%d plen=%u tot=%u cur_off=%u cur_tot=%u\n", (int)(sk - g_ksocks), p->len, p->tot_len,
                 sk->recv_offset, sk->recv_head ? sk->recv_head->tot_len : 0);

    if (sk->recv_head)
        pbuf_cat(sk->recv_head, p);
    else
        sk->recv_head = p;
    sk->recv_tail = p;
    while (sk->recv_tail->next)
        sk->recv_tail = sk->recv_tail->next;
    sk->recv_count++;

    /*
       不要把 tcp_recved() 放在这里。

       lwIP 的约定是"应用把数据取走后再 tcp_recved"，窗口才会重新打开。
       以前在收包回调里立刻 tcp_recved，会让发送端以为 64 KB 窗口一直空着，
       而应用队列只有 KSOCK_RECV_QMAX 个 pbuf；Python/pip 这种非阻塞
       SSL + poll 的读法稍慢一点，队列就满了，后续段被丢/重传，表现为
       每几百 ms 才前进一个 TLS record（实测 pip 下载请求 280s 都跑不完）。
       现在改为在 ksock_recv_locked() 真正 copy 给用户之后按 copied 字节数
       tcp_recved()，让窗口和应用消费速度对齐。
    */
    ksock_unblock(sk);
    ksock_notify_epoll((int)(sk - g_ksocks), EPOLLIN);
    return ERR_OK;
}

static err_t ksock_tcp_accept_cb(void *arg, struct tcp_pcb *newpcb, err_t err)
{
    ksock_t *sk = (ksock_t *)arg;
    if (!sk || err != ERR_OK || !newpcb)
        return ERR_VAL;

    if (sk->accept_count >= KSOCK_BACKLOG_MAX) {
        tcp_abort(newpcb);
        return ERR_ABRT;
    }

    int new_si = ksock_alloc();
    if (new_si < 0) {
        tcp_abort(newpcb);
        return ERR_ABRT;
    }

    ksock_t *nsk = &g_ksocks[new_si];
    memset(nsk, 0, sizeof(*nsk));
    nsk->refcount = 1;
    nsk->state = KSOCK_CONNECTED;
    nsk->proto = KSOCK_TCP;
    nsk->tcp_pcb = newpcb;
    nsk->remote_addr = ip4_addr_get_u32(&newpcb->remote_ip);
    nsk->remote_port = newpcb->remote_port;
    nsk->local_addr = ip4_addr_get_u32(&newpcb->local_ip);
    nsk->local_port = newpcb->local_port;

    tcp_arg(newpcb, nsk);
    tcp_recv(newpcb, ksock_tcp_recv_cb);
    tcp_err(newpcb, ksock_tcp_err_cb);
    tcp_sent(newpcb, ksock_tcp_sent_cb);

    sk->accept_queue[sk->accept_tail] = new_si;
    sk->accept_tail = (sk->accept_tail + 1) % KSOCK_BACKLOG_MAX;
    sk->accept_count++;
    ksock_unblock(sk);
    ksock_notify_epoll((int)(sk - g_ksocks), EPOLLIN);
    return ERR_OK;
}

static err_t ksock_tcp_connected_cb(void *arg, struct tcp_pcb *tpcb, err_t err)
{
    (void)tpcb;
    ksock_t *sk = (ksock_t *)arg;
    if (!sk)
        return ERR_VAL;

    if (err == ERR_OK) {
        sk->state = KSOCK_CONNECTED;
        sk->remote_addr = ip4_addr_get_u32(&tpcb->remote_ip);
        sk->remote_port = tpcb->remote_port;
    } else {
        sk->last_err = -111; /* ECONNREFUSED */
    }
    ksock_unblock(sk);
    ksock_notify_epoll((int)(sk - g_ksocks), err == ERR_OK ? EPOLLOUT : EPOLLERR);
    return ERR_OK;
}

static void ksock_tcp_err_cb(void *arg, err_t err)
{
    ksock_t *sk = (ksock_t *)arg;
    if (!sk)
        return;

    sk->tcp_pcb = NULL;
    switch (err) {
    case ERR_RST:
        sk->last_err = -104;
        break; /* ECONNRESET */
    case ERR_ABRT:
        sk->last_err = -103;
        break; /* ECONNABORTED */
    default:
        sk->last_err = -5;
        break; /* EIO */
    }
    sk->recv_eof = true;
    ksock_unblock(sk);
    ksock_notify_epoll((int)(sk - g_ksocks), EPOLLERR | EPOLLHUP);
}

static err_t ksock_tcp_sent_cb(void *arg, struct tcp_pcb *tpcb, u16_t len)
{
    (void)tpcb;
    (void)len;
    ksock_t *sk = (ksock_t *)arg;
    if (sk) {
        ksock_unblock(sk);
        ksock_notify_epoll((int)(sk - g_ksocks), EPOLLOUT);
    }
    return ERR_OK;
}

/* ── lwIP UDP callback ───────────────────────────────────────── */

static void ksock_udp_recv_cb(void *arg, struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *addr, u16_t port)
{
    (void)pcb;
    ksock_t *sk = (ksock_t *)arg;
    if (!sk || !p) {
        if (p)
            pbuf_free(p);
        return;
    }

    if (sk->recv_count >= KSOCK_RECV_QMAX) {
        pbuf_free(p);
        return;
    }

    sk->udp_recv_addr = ip4_addr_get_u32(addr);
    sk->udp_recv_port = port;

    if (sk->recv_tail)
        pbuf_chain(sk->recv_tail, p);
    else
        sk->recv_head = p;
    sk->recv_tail = p;
    sk->recv_count++;
    ksock_unblock(sk);
    ksock_notify_epoll((int)(sk - g_ksocks), EPOLLIN);
}

/* ── lwIP RAW(ICMP) callback ─────────────────────────────────── */

/*
   只吃 ICMP echo reply：echo request 必须交回 lwIP，内核才能继续回别人的
   ping。raw_input 在 ip4_input 剥 IP 头之前调用，所以 p->payload 指向 IP
   头，正好符合 Linux raw socket "recvfrom 返回 IP 头 + 载荷" 的语义。
*/
static u8_t ksock_raw_recv_cb(void *arg, struct raw_pcb *pcb, struct pbuf *p, const ip_addr_t *addr)
{
    (void)pcb;
    ksock_t *sk = (ksock_t *)arg;

    if (!sk || !p || p->tot_len < sizeof(struct ip_hdr))
        return 0;

    struct ip_hdr iph;
    if (pbuf_copy_partial(p, &iph, sizeof(iph), 0) != sizeof(iph))
        return 0;
    if (IPH_PROTO(&iph) != KSOCK_IPPROTO_ICMP)
        return 0;

    uint16_t hlen = IPH_HL_BYTES(&iph);
    uint8_t type = 0;
    if (pbuf_copy_partial(p, &type, 1, hlen) != 1 || type != KSOCK_ICMP_ECHO_REPLY)
        return 0; /* echo request / ICMP 错误留给 lwIP */

    if (sk->raw_q_count >= KSOCK_RECV_QMAX)
        return 0; /* 队列满：不吃，lwIP 会丢掉 */

    /* 拍平：raw 包本身可能是链，队列按"一包一个 pbuf"管理 */
    struct pbuf *flat = pbuf_alloc(PBUF_RAW, p->tot_len, PBUF_RAM);
    if (!flat)
        return 0;
    if (pbuf_copy(flat, p) != ERR_OK) {
        pbuf_free(flat);
        return 0;
    }

    uint16_t tail = (uint16_t)((sk->raw_q_head + sk->raw_q_count) % KSOCK_RECV_QMAX);
    sk->raw_q[tail] = flat;
    sk->raw_q_src[tail] = addr ? ip4_addr_get_u32(addr) : 0;
    sk->raw_q_count++;

    pbuf_free(p); /* 吃掉：raw recv 返回 1 时由回调负责释放 */
    ksock_unblock(sk);
    ksock_notify_epoll((int)(sk - g_ksocks), EPOLLIN);
    return 1;
}

/* ── public API ──────────────────────────────────────────────── */

int ksock_create(int domain, int type, int protocol)
{
    int rc = 0;

    if (domain != 2 /* AF_INET */ && domain != 16 /* AF_NETLINK */)
        return -97; /* EAFNOSUPPORT */

    net_core_lock();

    int si = ksock_alloc();
    if (si < 0) {
        rc = -24; /* EMFILE */
        goto out;
    }

    ksock_t *sk = &g_ksocks[si];
    memset(sk, 0, sizeof(*sk));
    sk->refcount = 1;

    int sock_type = type & 0xFF;

    if (domain == 16 /* AF_NETLINK */) {
        if (sock_type != KSOCK_SOCK_RAW || protocol != 0 /* NETLINK_ROUTE */) {
            rc = -93; /* EPROTONOSUPPORT */
            goto out;
        }
        sk->proto = KSOCK_NETLINK;
        sk->state = KSOCK_CREATED;
        rc = si;
        goto out;
    }

    if (sock_type == 1) { /* SOCK_STREAM */
        sk->proto = KSOCK_TCP;
        sk->tcp_pcb = tcp_new_ip_type(IPADDR_TYPE_V4);
        if (!sk->tcp_pcb) {
            sk->state = KSOCK_FREE;
            rc = -105; /* ENOBUFS */
            goto out;
        }
        tcp_arg(sk->tcp_pcb, sk);
        tcp_recv(sk->tcp_pcb, ksock_tcp_recv_cb);
        tcp_err(sk->tcp_pcb, ksock_tcp_err_cb);
        tcp_sent(sk->tcp_pcb, ksock_tcp_sent_cb);
    } else if (sock_type == 2) { /* SOCK_DGRAM */
        sk->proto = KSOCK_UDP;
        sk->udp_pcb = udp_new();
        if (!sk->udp_pcb) {
            sk->state = KSOCK_FREE;
            rc = -105;
            goto out;
        }
        udp_recv(sk->udp_pcb, ksock_udp_recv_cb, sk);
    } else if (sock_type == KSOCK_SOCK_RAW) {
        /*
           raw socket：目前只支持 ICMP（ping 用）。限定协议也避免 SOCK_RAW +
           IPPROTO_TCP/UDP 绕过 tcp/udp 的 pcb 管理。
        */
        if (protocol != KSOCK_IPPROTO_ICMP) {
            rc = -93; /* EPROTONOSUPPORT */
            goto out;
        }
        sk->proto = KSOCK_RAW;
        sk->raw_pcb = raw_new((u8_t)protocol);
        if (!sk->raw_pcb) {
            sk->state = KSOCK_FREE;
            rc = -105;
            goto out;
        }
        raw_recv(sk->raw_pcb, ksock_raw_recv_cb, sk);
    } else {
        rc = -95; /* ENOTSUP */
        goto out;
    }

    sk->state = KSOCK_CREATED;
    rc = si;

out:
    net_core_unlock();
    return rc;
}

int ksock_bind(int si, uint32_t addr, uint16_t port)
{
    int ret = 0;

    net_core_lock();

    ksock_t *sk = ksock_get(si);
    if (!sk) {
        ret = -9; /* EBADF */
        goto out;
    }

    ip_addr_t bind_addr;
    ip_addr_set_ip4_u32(&bind_addr, addr);
    err_t rc;

    if (sk->proto == KSOCK_NETLINK) {
        ret = netlink_bind(&sk->nl, addr);
        sk->state = KSOCK_BOUND;
        goto out;
    }

    if (sk->proto == KSOCK_TCP) {
        rc = tcp_bind(sk->tcp_pcb, &bind_addr, port);
    } else if (sk->proto == KSOCK_RAW) {
        rc = raw_bind(sk->raw_pcb, &bind_addr);
    } else {
        rc = udp_bind(sk->udp_pcb, &bind_addr, port);
    }

    if (rc == ERR_USE) {
        ret = -98; /* EADDRINUSE */
        goto out;
    }
    if (rc != ERR_OK) {
        KLOG_WARN("[ksock] bind failed si=%d addr=0x%x port=%u rc=%d\n", si, addr, port, rc);
        ret = -22; /* EINVAL */
        goto out;
    }

    sk->local_addr = addr;
    sk->local_port = port;
    sk->state = KSOCK_BOUND;

out:
    net_core_unlock();
    return ret;
}

int ksock_listen(int si, int backlog)
{
    int ret = 0;

    net_core_lock();

    ksock_t *sk = ksock_get(si);
    if (!sk || sk->proto != KSOCK_TCP) {
        ret = -9;
        goto out;
    }
    if (sk->state == KSOCK_LISTENING)
        goto out;

    if (backlog < 0) {
        ret = -22; /* EINVAL */
        goto out;
    }
    if (backlog == 0)
        backlog = 1;
    if (backlog > 255)
        backlog = 255;

    err_t err = ERR_OK;
    struct tcp_pcb *lpcb = tcp_listen_with_backlog_and_err(sk->tcp_pcb, (u8_t)backlog, &err);
    if (!lpcb) {
        KLOG_WARN("[ksock] listen failed si=%d port=%u backlog=%d rc=%d\n", si, sk->local_port, backlog, err);
        if (err == ERR_USE)
            ret = -98; /* EADDRINUSE */
        else if (err == ERR_MEM)
            ret = -105; /* ENOBUFS */
        else
            ret = -22; /* EINVAL */
        goto out;
    }

    sk->tcp_pcb = lpcb;
    tcp_arg(lpcb, sk);
    tcp_accept(lpcb, ksock_tcp_accept_cb);
    sk->state = KSOCK_LISTENING;

out:
    net_core_unlock();
    return ret;
}

int ksock_accept(int si, uint32_t *out_addr, uint16_t *out_port, int flags)
{
    int ret = -9;

    net_core_lock();

    ksock_t *sk = ksock_get(si);
    if (!sk || sk->state != KSOCK_LISTENING)
        goto out;

    int nonblock = (flags & KSOCK_MSG_DONTWAIT);

    while (sk->accept_count == 0) {
        if (sk->last_err) {
            ret = sk->last_err;
            goto out;
        }
        if (nonblock) {
            KLOG_SYSCALL("[ksock] accept would block si=%d flags=0x%x\n", si, flags);
            ret = -11; /* EAGAIN */
            goto out;
        }
        if (ksock_wait(sk)) {
            ret = -4; /* EINTR */
            goto out;
        }
    }

    int new_si = sk->accept_queue[sk->accept_head];
    sk->accept_head = (sk->accept_head + 1) % KSOCK_BACKLOG_MAX;
    sk->accept_count--;

    ksock_t *nsk = ksock_get(new_si);
    if (!nsk) {
        ret = -9;
        goto out;
    }

#if TCP_LISTEN_BACKLOG
    if (nsk->tcp_pcb)
        tcp_backlog_accepted(nsk->tcp_pcb);
#endif

    if (out_addr)
        *out_addr = nsk->remote_addr;
    if (out_port)
        *out_port = nsk->remote_port;

    ret = new_si;

out:
    net_core_unlock();
    return ret;
}

int ksock_connect(int si, uint32_t addr, uint16_t port)
{
    int ret = -9;

    net_core_lock();

    ksock_t *sk = ksock_get(si);
    if (!sk)
        goto out;

    if (sk->proto == KSOCK_TCP) {
        ip_addr_t dest;
        ip_addr_set_ip4_u32(&dest, addr);
        sk->state = KSOCK_CONNECTING;
        sk->last_err = 0;

        err_t rc = tcp_connect(sk->tcp_pcb, &dest, port, ksock_tcp_connected_cb);
        if (rc != ERR_OK) {
            ret = -101; /* ENETUNREACH */
            goto out;
        }

        while (sk->state == KSOCK_CONNECTING && !sk->last_err) {
            if (ksock_wait(sk)) {
                ret = -4; /* EINTR */
                goto out;
            }
        }

        ret = sk->last_err ? sk->last_err : 0;
    } else if (sk->proto == KSOCK_RAW) {
        ip_addr_t dest;
        ip_addr_set_ip4_u32(&dest, addr);
        raw_connect(sk->raw_pcb, &dest);
        sk->remote_addr = addr;
        sk->remote_port = port;
        sk->state = KSOCK_CONNECTED;
        ret = 0;
    } else {
        ip_addr_t dest;
        ip_addr_set_ip4_u32(&dest, addr);
        udp_connect(sk->udp_pcb, &dest, port);
        sk->remote_addr = addr;
        sk->remote_port = port;
        sk->state = KSOCK_CONNECTED;
        ret = 0;
    }

out:
    net_core_unlock();
    return ret;
}

static int ksock_send_locked(int si, const void *buf, size_t len, int flags)
{
    int ret = -9;

    ksock_t *sk = ksock_get(si);
    if (!sk)
        goto out;

    int nonblock = (flags & KSOCK_MSG_DONTWAIT);

    if (sk->proto == KSOCK_NETLINK) {
        ret = netlink_send(&sk->nl, buf, len);
        goto out;
    }

    if (sk->proto == KSOCK_TCP) {
        if (sk->state != KSOCK_CONNECTED || !sk->tcp_pcb) {
            ret = -107; /* ENOTCONN */
            goto out;
        }

        size_t sent = 0;
        while (sent < len) {
            if (sk->last_err) {
                ret = sk->last_err;
                goto out;
            }
            if (!sk->tcp_pcb) {
                ret = -104;
                goto out;
            }

            u16_t sndbuf = tcp_sndbuf(sk->tcp_pcb);
            if (sndbuf == 0) {
                /*
                   对端已经关闭（FIN/RST 都算）：继续等发送窗口只会永久睡死。
                   dropbear 的 pre-auth 子进程正是在这里给一个已经断开的连接
                   写 banner，然后永远卡住 —— 每个这样的僵尸子进程占一个
                   TASK_MAX 槽 + 一个 ksock/fd，几十次重连后 SSH 就进不来了。
                */
                if (sk->recv_eof) {
                    ret = -32; /* EPIPE */
                    goto out;
                }
                if (nonblock) {
                    ret = sent > 0 ? (int)sent : -11; /* EAGAIN */
                    goto out;
                }
                if (ksock_wait(sk)) {
                    ret = sent > 0 ? (int)sent : -4; /* EINTR */
                    goto out;
                }
                continue;
            }

            u16_t chunk = (u16_t)((len - sent) < sndbuf ? (len - sent) : sndbuf);
            err_t rc = tcp_write(sk->tcp_pcb, (const uint8_t *)buf + sent, chunk, TCP_WRITE_FLAG_COPY);
            if (rc != ERR_OK) {
                tcp_output(sk->tcp_pcb);
                ret = sent > 0 ? (int)sent : -105;
                goto out;
            }
            sent += chunk;
        }
        tcp_output(sk->tcp_pcb);
        ret = (int)sent;
    } else if (sk->proto == KSOCK_RAW) {
        if (sk->state != KSOCK_CONNECTED) {
            ret = -107; /* ENOTCONN */
            goto out;
        }
        ret = ksock_sendto_locked(si, buf, len, flags, sk->remote_addr, sk->remote_port);
    } else {
        ret = ksock_sendto_locked(si, buf, len, flags, sk->remote_addr, sk->remote_port);
    }

out:
    return ret;
}

int ksock_send(int si, const void *buf, size_t len, int flags)
{
    net_core_lock();
    int ret = ksock_send_locked(si, buf, len, flags);
    net_core_unlock();
    return ret;
}

static int ksock_recv_locked(int si, void *buf, size_t len, int flags)
{
    int ret = -9;

    ksock_t *sk = ksock_get(si);
    if (!sk)
        goto out;

    int nonblock = (flags & KSOCK_MSG_DONTWAIT);

    if (sk->proto == KSOCK_TCP) {
        while (!sk->recv_head) {
            if (sk->recv_eof) {
                ret = 0;
                goto out;
            }
            if (sk->last_err) {
                ret = sk->last_err;
                goto out;
            }
            if (nonblock) {
                ret = -11; /* EAGAIN */
                goto out;
            }
            if (ksock_wait(sk)) {
                ret = -4; /* EINTR */
                goto out;
            }
        }

        uint16_t avail = sk->recv_head->tot_len - sk->recv_offset;
        uint16_t to_copy = (uint16_t)((len < avail) ? len : avail);
        uint16_t copied = pbuf_copy_partial(sk->recv_head, buf, to_copy, sk->recv_offset);
        sk->recv_offset += copied;
        if (copied && sk->tcp_pcb)
            tcp_recved(sk->tcp_pcb, copied);

        /*
           把已经 copy 给用户的前缀 pbuf 从链上摘掉。

           不能等整条链读完再 pbuf_free(recv_head)：应用每次 read 都
           tcp_recved() 开窗，但旧 pbuf 一直挂在 recv_head 上，链的
           tot_len/recv_offset 是 u16 —— 大文件（numpy wheel 几 MB）下
           几十 KB 后就会回绕，TLS 看到的就是 record layer failure。
           这里每消费掉一个完整 pbuf 就摘链释放，链长始终只包含"还没被
           应用读走"的数据，窗口和内存都跟应用消费对齐。
        */
        while (sk->recv_head && sk->recv_offset >= sk->recv_head->len) {
            struct pbuf *old = sk->recv_head;
            sk->recv_head = old->next;
            sk->recv_offset = (uint16_t)(sk->recv_offset - old->len);
            old->next = NULL;
            pbuf_free(old);
        }
        if (!sk->recv_head) {
            sk->recv_tail = NULL;
            sk->recv_count = 0;
            sk->recv_offset = 0;
        }

        /* DEBUG: 显示读取的字节 (仅对1字节读取打印前32次) */
        {
            static int dbg_cnt = 0;
            if (len == 1 && dbg_cnt < 64) {
                unsigned char c = ((unsigned char *)buf)[0];
                KLOG_SYSCALL("[ksock_recv] si=%d off=%u tot=%u byte=0x%02x '%c'\n", si, sk->recv_offset,
                             sk->recv_head ? sk->recv_head->tot_len : 0, c, (c >= 0x20 && c < 0x7f) ? c : '.');
                dbg_cnt++;
            }
        }

        ret = (int)copied;
    } else {
        uint32_t dummy_addr;
        uint16_t dummy_port;
        ret = ksock_recvfrom_locked(si, buf, len, flags, &dummy_addr, &dummy_port);
    }

out:
    return ret;
}

int ksock_recv(int si, void *buf, size_t len, int flags)
{
    net_core_lock();
    int ret = ksock_recv_locked(si, buf, len, flags);
    net_core_unlock();
    return ret;
}

static int ksock_sendto_locked(int si, const void *buf, size_t len, int flags, uint32_t addr, uint16_t port)
{
    (void)flags;
    int ret = -9;

    ksock_t *sk = ksock_get(si);
    if (!sk)
        goto out;

    if (sk->proto == KSOCK_NETLINK) {
        ret = netlink_send(&sk->nl, buf, len);
        goto out;
    }

    if (sk->proto == KSOCK_TCP) {
        ret = ksock_send_locked(si, buf, len, flags);
        goto out;
    }

    if (sk->proto == KSOCK_RAW) {
        struct pbuf *p = pbuf_alloc(PBUF_RAW, (u16_t)len, PBUF_RAM);
        if (!p) {
            ret = -105;
            goto out;
        }
        if (pbuf_take(p, buf, (u16_t)len) != ERR_OK) {
            pbuf_free(p);
            ret = -105;
            goto out;
        }

        ip_addr_t dest;
        ip_addr_set_ip4_u32(&dest, addr);
        err_t rc = raw_sendto(sk->raw_pcb, p, &dest);
        pbuf_free(p);
        ret = rc == ERR_OK ? (int)len : -105;
        goto out;
    }

    struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, (u16_t)len, PBUF_RAM);
    if (!p) {
        ret = -105;
        goto out;
    }
    memcpy(p->payload, buf, len);

    ip_addr_t dest;
    ip_addr_set_ip4_u32(&dest, addr);
    err_t rc = udp_sendto(sk->udp_pcb, p, &dest, port);
    pbuf_free(p);

    ret = rc == ERR_OK ? (int)len : -105;

out:
    return ret;
}

int ksock_sendto(int si, const void *buf, size_t len, int flags, uint32_t addr, uint16_t port)
{
    net_core_lock();
    int ret = ksock_sendto_locked(si, buf, len, flags, addr, port);
    net_core_unlock();
    return ret;
}

static int ksock_recvfrom_locked(int si, void *buf, size_t len, int flags, uint32_t *out_addr, uint16_t *out_port)
{
    int ret = -9;

    ksock_t *sk = ksock_get(si);
    if (!sk)
        goto out;

    int nonblock = (flags & KSOCK_MSG_DONTWAIT);

    if (sk->proto == KSOCK_NETLINK) {
        ret = netlink_recv(&sk->nl, buf, len);
        if (out_addr)
            *out_addr = 0;
        if (out_port)
            *out_port = 0;
        goto out;
    }

    if (sk->proto == KSOCK_TCP) {
        ret = ksock_recv_locked(si, buf, len, flags);
        goto out;
    }

    if (sk->proto == KSOCK_RAW) {
        while (sk->raw_q_count == 0) {
            if (nonblock) {
                ret = -11; /* EAGAIN */
                goto out;
            }
            if (ksock_wait(sk)) {
                ret = -4; /* EINTR */
                goto out;
            }
        }

        struct pbuf *p = sk->raw_q[sk->raw_q_head];
        uint32_t src = sk->raw_q_src[sk->raw_q_head];
        sk->raw_q[sk->raw_q_head] = NULL;
        sk->raw_q_head = (uint16_t)((sk->raw_q_head + 1) % KSOCK_RECV_QMAX);
        sk->raw_q_count--;

        uint16_t to_copy = (uint16_t)(len < p->tot_len ? len : p->tot_len);
        uint16_t copied = pbuf_copy_partial(p, buf, to_copy, 0);
        pbuf_free(p);

        if (out_addr)
            *out_addr = src;
        if (out_port)
            *out_port = 0;
        ret = (int)copied;
        goto out;
    }

    while (!sk->recv_head) {
        if (sk->last_err) {
            ret = sk->last_err;
            goto out;
        }
        if (nonblock) {
            ret = -11; /* EAGAIN */
            goto out;
        }
        if (ksock_wait(sk)) {
            ret = -4; /* EINTR */
            goto out;
        }
    }

    struct pbuf *p = sk->recv_head;
    uint16_t copied = pbuf_copy_partial(p, buf, (u16_t)len, 0);
    sk->recv_head = p->next;
    if (p->next)
        pbuf_ref(p->next);
    else
        sk->recv_tail = NULL;
    sk->recv_count--;
    pbuf_free(p);

    if (out_addr)
        *out_addr = sk->udp_recv_addr;
    if (out_port)
        *out_port = sk->udp_recv_port;

    ret = (int)copied;

out:
    return ret;
}

int ksock_recvfrom(int si, void *buf, size_t len, int flags, uint32_t *out_addr, uint16_t *out_port)
{
    net_core_lock();
    int ret = ksock_recvfrom_locked(si, buf, len, flags, out_addr, out_port);
    net_core_unlock();
    return ret;
}

int ksock_close(int si)
{
    int ret = -9;

    net_core_lock();

    ksock_t *sk = ksock_get(si);
    if (!sk)
        goto out;

    if (--sk->refcount > 0) {
        ret = 0;
        goto out;
    }

    /* close pre-allocated sockets in accept queue */
    if (sk->state == KSOCK_LISTENING) {
        while (sk->accept_count > 0) {
            int child_si = sk->accept_queue[sk->accept_head];
            sk->accept_head = (sk->accept_head + 1) % KSOCK_BACKLOG_MAX;
            sk->accept_count--;
            ksock_close(child_si);
        }
    }

    if (sk->proto == KSOCK_NETLINK) {
        netlink_close(&sk->nl);
    } else if (sk->proto == KSOCK_TCP && sk->tcp_pcb) {
        tcp_arg(sk->tcp_pcb, NULL);

        /*
           LISTEN pcb 上不能调 tcp_recv/tcp_err/tcp_sent：lwIP 这三个函数都有
           LWIP_ASSERT(pcb->state != LISTEN)，而 cc.h 里 LWIP_PLATFORM_ASSERT
           是 `do {} while (1)` —— 在持有 net_core_lock 的情况下死循环，整机网络
           立刻停摆。python -m http.server 退出时 close(listen_fd) 就会走到这里。
        */
        if (sk->tcp_pcb->state == LISTEN) {
            tcp_accept(sk->tcp_pcb, NULL);
        } else {
            tcp_recv(sk->tcp_pcb, NULL);
            tcp_err(sk->tcp_pcb, NULL);
            tcp_sent(sk->tcp_pcb, NULL);
        }
        tcp_close(sk->tcp_pcb);
    } else if (sk->proto == KSOCK_UDP && sk->udp_pcb) {
        udp_remove(sk->udp_pcb);
    } else if (sk->proto == KSOCK_RAW && sk->raw_pcb) {
        raw_recv(sk->raw_pcb, NULL, NULL);
        raw_remove(sk->raw_pcb);
    }

    /* free raw packet queue */
    for (int i = 0; i < KSOCK_RECV_QMAX; i++) {
        if (sk->raw_q[i]) {
            pbuf_free(sk->raw_q[i]);
            sk->raw_q[i] = NULL;
        }
    }

    /* free recv queue：pbuf_free() 会释放整条链，不要再手工 pbuf_ref(next)
       逐个 free —— 那样 next 的 ref 被抬高，pbuf_free 在 ref>1 时提前返回，
       每个 pbuf 都漏掉，下载几百 KB 后 pbuf 池就干了。 */
    if (sk->recv_head) {
        pbuf_free(sk->recv_head);
        sk->recv_head = NULL;
        sk->recv_tail = NULL;
        sk->recv_count = 0;
        sk->recv_offset = 0;
    }

    memset(sk, 0, sizeof(*sk));
    ret = 0;

out:
    net_core_unlock();
    return ret;
}

int ksock_shutdown(int si, int how)
{
    int ret = -9;

    net_core_lock();

    ksock_t *sk = ksock_get(si);
    if (!sk)
        goto out;

    if (sk->proto == KSOCK_TCP && sk->tcp_pcb) {
        int shut_rx = (how == 0 || how == 2) ? 1 : 0;
        int shut_tx = (how == 1 || how == 2) ? 1 : 0;
        tcp_shutdown(sk->tcp_pcb, shut_rx, shut_tx);
    }
    ret = 0;

out:
    net_core_unlock();
    return ret;
}

int ksock_setsockopt(int si, int level, int optname, const void *optval, uint32_t optlen)
{
    int ret = -9;

    net_core_lock();

    ksock_t *sk = ksock_get(si);
    if (!sk)
        goto out;

    if (sk->proto == KSOCK_TCP && level == KSOCK_IPPROTO_TCP && optname == KSOCK_TCP_NODELAY) {
        if (!optval || optlen < sizeof(int)) {
            ret = -22; /* EINVAL */
            goto out;
        }

        int enabled = *(const int *)optval;
        if (sk->tcp_pcb) {
            if (enabled)
                tcp_nagle_disable(sk->tcp_pcb);
            else
                tcp_nagle_enable(sk->tcp_pcb);
        }
        KLOG_SYSCALL("[ksock] TCP_NODELAY si=%d enabled=%d\n", si, enabled != 0);
        ret = 0;
        goto out;
    }

    /*
       SO_REUSEADDR 必须真的落到 lwIP 的 pcb 上：python -m http.server 关闭后，
       已完成的连接会留在 TIME_WAIT，tcp_bind 只放行"新旧 pcb 都设了
       SOF_REUSEADDR"的绑定，否则立刻重启就是 EADDRINUSE。
    */
    if (level == KSOCK_SOL_SOCKET && optname == KSOCK_SO_REUSEADDR) {
        if (!optval || optlen < sizeof(int)) {
            ret = -22; /* EINVAL */
            goto out;
        }
        int on = *(const int *)optval;
        if (sk->tcp_pcb) {
            if (on)
                ip_set_option(sk->tcp_pcb, SOF_REUSEADDR);
            else
                ip_reset_option(sk->tcp_pcb, SOF_REUSEADDR);
        }
        if (sk->udp_pcb) {
            if (on)
                ip_set_option(sk->udp_pcb, SOF_REUSEADDR);
            else
                ip_reset_option(sk->udp_pcb, SOF_REUSEADDR);
        }
        ret = 0;
        goto out;
    }

    if (sk->proto == KSOCK_RAW && level == KSOCK_IPPROTO_IP && optname == KSOCK_IP_TTL) {
        if (!optval || optlen < sizeof(int)) {
            ret = -22; /* EINVAL */
            goto out;
        }
        if (sk->raw_pcb)
            sk->raw_pcb->ttl = (u8_t)(*(const int *)optval);
        ret = 0;
        goto out;
    }

    (void)level;
    (void)optname;
    (void)optval;
    (void)optlen;
    ret = 0;

out:
    net_core_unlock();
    return ret;
}

int ksock_getsockopt(int si, int level, int optname, void *optval, uint32_t *optlen)
{
    int ret = -9;

    net_core_lock();

    ksock_t *sk = ksock_get(si);
    if (!sk)
        goto out;

    if (optval && optlen && *optlen >= 4) {
        int value;

        if (level == 1 /* SOL_SOCKET */ && optname == 3 /* SO_TYPE */) {
            /* Python ssl.py 用 getsockopt(SO_TYPE) 判断是不是流式 socket；
               原来这里一律返回 last_err=0，ssl 就报
               "only stream sockets are supported"，pip 的 HTTPS 全挂。 */
            value = (sk->proto == KSOCK_UDP)   ? 2 /* SOCK_DGRAM */
                    : (sk->proto == KSOCK_RAW) ? 3 /* SOCK_RAW */
                                               : 1 /* SOCK_STREAM */;
        } else if (level == 1 /* SOL_SOCKET */ && optname == 4 /* SO_ERROR */) {
            value = sk->last_err ? -sk->last_err : 0;
            sk->last_err = 0;
        } else {
            value = sk->last_err ? -sk->last_err : 0;
        }

        *(int *)optval = value;
        *optlen = 4;
    }
    ret = 0;

out:
    net_core_unlock();
    return ret;
}

int ksock_getsockname(int si, uint32_t *addr, uint16_t *port)
{
    int ret = -9;

    net_core_lock();

    ksock_t *sk = ksock_get(si);
    if (!sk)
        goto out;
    if (addr)
        *addr = sk->local_addr;
    if (port)
        *port = sk->local_port;
    ret = 0;

out:
    net_core_unlock();
    return ret;
}

int ksock_getpeername(int si, uint32_t *addr, uint16_t *port)
{
    int ret = -9;

    net_core_lock();

    ksock_t *sk = ksock_get(si);
    if (!sk)
        goto out;
    if (sk->state != KSOCK_CONNECTED) {
        ret = -107;
        goto out;
    }
    if (addr)
        *addr = sk->remote_addr;
    if (port)
        *port = sk->remote_port;
    ret = 0;

out:
    net_core_unlock();
    return ret;
}

bool ksock_poll_readable(int si)
{
    bool ret = false;

    net_core_lock();

    ksock_t *sk = ksock_get(si);
    if (!sk)
        goto out;
    if (sk->state == KSOCK_LISTENING)
        ret = sk->accept_count > 0;
    else if (sk->proto == KSOCK_NETLINK)
        ret = netlink_readable(&sk->nl);
    else if (sk->proto == KSOCK_RAW)
        ret = sk->raw_q_count > 0;
    else
        ret = sk->recv_head != NULL || sk->recv_eof;

out:
    net_core_unlock();
    return ret;
}

bool ksock_poll_writable(int si)
{
    bool ret = false;

    net_core_lock();

    ksock_t *sk = ksock_get(si);
    if (!sk)
        goto out;
    if (sk->proto == KSOCK_TCP && sk->tcp_pcb)
        ret = tcp_sndbuf(sk->tcp_pcb) > 0;
    else
        ret = true;

out:
    net_core_unlock();
    return ret;
}

bool ksock_is_netlink(int si)
{
    net_core_lock();
    ksock_t *sk = ksock_get(si);
    bool ret = sk && sk->proto == KSOCK_NETLINK;
    net_core_unlock();
    return ret;
}

uint32_t ksock_netlink_pid(int si)
{
    net_core_lock();
    ksock_t *sk = ksock_get(si);
    uint32_t ret = sk && sk->proto == KSOCK_NETLINK ? netlink_pid(&sk->nl) : 0;
    net_core_unlock();
    return ret;
}
