/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

#include "net/net.h"
#include "task/rt_event.h"
#include "driver/time.h"

#include "klog.h"
#include "string.h"
#include "demo/bwtest.h"
#include "demo/tcp_echo.h"
#include "services/dhcp_server.h"
#include "task/mutex.h"
#include "task/task.h"

#include "lwip/init.h"
#include "lwip/ip4_addr.h"
#include "lwip/netif.h"
#include "lwip/timeouts.h"

#include "netif/ethernet.h"
#include "lwip_port/netif_avatar.h"
#include "net/wifi_netif.h"

#include "demo/http_server.h"

static struct netif g_lwip_netif;
static int g_net_ready;
static rt_event_t g_net_wake;
static volatile uint64_t g_poll_iters;
static volatile uint64_t g_poll_busy_ns;

/*
   lwIP 核心锁。net_init() 里初始化；net_poll_once() 和 ksocket 的每次
   lwIP 调用都在它里面。可重入（mutex 自带 owner+count），因此
   net_poll_once() 内部的 lwIP 回调再进 ksock_* 不会自死锁。

   注意：这是睡眠锁，持锁时不能 task_block() —— ksocket 在等待
   recv/send 条件时先 net_core_unlock()，睡醒后再 lock。
*/
static mutex_t g_net_core_mutex;
static bool g_net_core_ready;

void net_core_lock(void)
{
    if (g_net_core_ready)
        mutex_lock(&g_net_core_mutex);
}

void net_core_unlock(void)
{
    if (g_net_core_ready)
        mutex_unlock(&g_net_core_mutex);
}

void net_init(void)
{
    ip4_addr_t ipaddr;
    ip4_addr_t netmask;
    ip4_addr_t gw;
    ip4_addr_t lease;

    /* 必须在任何 ksock / net_poll 调用之前；此时调度器已由 task_init() 拉起。 */
    mutex_init(&g_net_core_mutex);
    rt_event_init(&g_net_wake);
    g_net_core_ready = true;

#if defined(PLATFORM_RK3588)
    /* 真机：PC 网口 192.168.100.1/24，板子 .2 */
    IP4_ADDR(&ipaddr, 192, 168, 100, 2);
    IP4_ADDR(&netmask, 255, 255, 255, 0);
    IP4_ADDR(&gw, 192, 168, 100, 1);
    IP4_ADDR(&lease, 192, 168, 100, 1);
#else
    IP4_ADDR(&ipaddr, 192, 168, 7, 1);
    IP4_ADDR(&netmask, 255, 255, 255, 0);
    IP4_ADDR(&gw, 192, 168, 7, 2); /* QEMU user-net 的宿主/网关 */
    IP4_ADDR(&lease, 192, 168, 7, 2);
#endif

    lwip_init();

    if (!netif_add(&g_lwip_netif, &ipaddr, &netmask, &gw, NULL, avatar_netif_init, ethernet_input)) {
        KLOG_ERROR("[net] netif_add failed\n");
        return;
    }

    netif_set_default(&g_lwip_netif);
    netif_set_up(&g_lwip_netif);
    netif_set_link_up(&g_lwip_netif);
    g_net_ready = 1;

    /*
       lo 由 lwip_init() -> netif_init() 在 av0 之前加进 netif_list，
       地址是 lwIP 写死的 127.0.0.1/8，并且已经 set_up/link_up。
       这里只确认一下它真的在：没在的话 127.0.0.1 的 bind/connect 会
       超时，症状很像 lwIP 没初始化，实际是 LWIP_HAVE_LOOPIF 没开。
    */
    struct netif *lo = netif_find("lo0");
    if (lo) {
        KLOG_INFO("[net] loopback lo 127.0.0.1/8 up\n");
    } else {
        KLOG_WARN("[net] loopback interface missing (LWIP_HAVE_LOOPIF?)\n");
    }

    /*
       WiFi STA（wlan0/wl0）作为第二个 netif。WiFi 驱动在 net_init() 之前
       已经完成 scan/auth/assoc/4-way，这里只负责把它接进 lwIP 并启动 DHCP。
       有线 av0 仍是默认网卡；192.168.1.0/24 会按 netmask 走 wl0。
       没编 WiFi / 没关联时 wifi_netif_add() 返回 -1，不影响有线网络。
    */
    if (wifi_netif_add() == 0)
        KLOG_INFO("[net] WiFi netif wl0 ready\n");

    /*
       收包中断不唤醒任何任务(原因见下面"收包唤醒链路(暂缓)")：
       驱动在 ISR 里只调 netdev_rx_wakeup() 置一个"有新帧"的标志, net-poll
       用 netdev_rx_pending() 读它来挡掉空轮询。net-poll 本身走协作式让出,
       始终在就绪队列里, 不存在"需要被唤醒"这回事。

       等异常返回路径能支持"任务上下文里阻塞, 由中断唤醒"之后, 再在这里挂
       真正唤醒 net-poll 的钩子。
    */

    KLOG_INFO("[net] IPv4 addr=%u.%u.%u.%u mask=%u.%u.%u.%u gw=%u.%u.%u.%u\n", ip4_addr1(&ipaddr), ip4_addr2(&ipaddr),
              ip4_addr3(&ipaddr), ip4_addr4(&ipaddr), ip4_addr1(&netmask), ip4_addr2(&netmask), ip4_addr3(&netmask),
              ip4_addr4(&netmask), ip4_addr1(&gw), ip4_addr2(&gw), ip4_addr3(&gw), ip4_addr4(&gw));
#if !defined(PLATFORM_RK3588)
    dhcp_server_init(&ipaddr, &netmask, &lease);
#endif
    tcp_echo_init();
    bwtest_init();
#if defined(RUN_NGINX_TEST)
    KLOG_INFO("[http] kernel HTTP server disabled for nginx test\n");
#else
    http_server_init();
#endif
}

static void fill_net_info(struct netif *n, net_info_t *out, const char *name, bool loop)
{
    memset(out, 0, sizeof(*out));
    for (int i = 0; name[i] && i < (int)sizeof(out->name) - 1; i++)
        out->name[i] = name[i];
    out->name[sizeof(out->name) - 1] = '\0';
    if (!loop)
        memcpy(out->mac, n->hwaddr, 6);
    out->ip = ip4_addr_get_u32(netif_ip4_addr(n));
    out->netmask = ip4_addr_get_u32(netif_ip4_netmask(n));
    out->gw = ip4_addr_get_u32(netif_ip4_gw(n));
    /* lwIP 的 loopif 故意把 mtu 设成 0（表示不做分片）。用户空间看到
       0 会很奇怪，按 Linux 的惯例报 65536。 */
    out->mtu = loop ? 65536U : n->mtu;
    out->up = netif_is_up(n) != 0;
    out->link_up = netif_is_link_up(n) != 0;
#if MIB2_STATS
    out->rx_packets = n->mib2_counters.ifinucastpkts + n->mib2_counters.ifinnucastpkts;
    out->tx_packets = n->mib2_counters.ifoutucastpkts + n->mib2_counters.ifoutnucastpkts;
    out->rx_bytes = n->mib2_counters.ifinoctets;
    out->tx_bytes = n->mib2_counters.ifoutoctets;
#endif
    out->index = netif_get_index(n);
    out->loop = loop;
}

int net_get_info(net_info_t *out)
{
    struct netif *n = &g_lwip_netif;

    if (!out || !g_net_ready || !netif_is_up(n))
        return -1;

    /*
       固定返回有线 av0，而不是 netif_default：默认网卡可以切到 wl0
       （`ip route replace default via 192.168.1.1`），但 `ip addr` /
       `ip link` 仍然要同时列出 av0 和 wl0。
    */
    fill_net_info(n, out, "av0", false);
    return 0;
}

int net_get_wifi_info(net_info_t *out)
{
    struct netif *n = wifi_netif_get();

    if (!out || !n || !g_net_ready)
        return -1;
    if (ip4_addr_isany_val(*netif_ip4_addr(n)))
        return -1;

    fill_net_info(n, out, "wl0", false);
    return 0;
}

int net_get_default_info(net_info_t *out)
{
    struct netif *wl;

    if (!out || !g_net_ready || !netif_default)
        return -1;

    wl = wifi_netif_get();
    if (netif_default == &g_lwip_netif)
        fill_net_info(netif_default, out, "av0", false);
    else if (wl && netif_default == wl)
        fill_net_info(netif_default, out, "wl0", false);
    else
        fill_net_info(netif_default, out, "net", false);
    return 0;
}

int net_set_default_by_index(int index)
{
    struct netif *wl;

    if (!g_net_ready || index <= 0)
        return -1;

    wl = wifi_netif_get();
    if (index == netif_get_index(&g_lwip_netif))
        netif_set_default(&g_lwip_netif);
    else if (wl && index == netif_get_index(wl))
        netif_set_default(wl);
    else
        return -1;
    return 0;
}

int net_get_loop_info(net_info_t *out)
{
    if (!out || !g_net_ready)
        return -1;

    struct netif *n = netif_find("lo0");
    if (!n)
        return -1;

    fill_net_info(n, out, "lo", true);
    return 0;
}

void net_poll_once(void)
{
    if (!g_net_ready)
        return;

    /*
       把一次 poll 拆成几段持锁，loopback 放最前面：
       net-poll 在 CPU7 上持续跑 WiFi/eth，若整段都持着 lwIP core lock，
       userspace 的 sendto/recvfrom（ping localhost、SSH）会被 WiFi 的
       64 帧 napi 轮询挡在锁外 50~500ms。拆开后每一段的持锁时间大幅缩短，
       且 loopback 不再排在 WiFi RX 后面。
    */
    net_core_lock();
    netif_poll_all();
    sys_check_timeouts();
    net_core_unlock();

    net_core_lock();
    avatar_lwip_poll_rx(&g_lwip_netif);
    net_core_unlock();

    /* WiFi RX + DHCP 进度（无 WiFi 构建是空桩） */
    net_core_lock();
    wifi_netif_poll();
    net_core_unlock();

    net_core_lock();
    netif_poll_all();
    bwtest_poll();
    net_core_unlock();
}

/* ── 收包唤醒链路(暂缓)──────────────────────────────────────────────── */

/*
   目标形态是：net-poll 空闲时 task_block() 阻塞, 由收包中断唤醒。这样它在
   没有流量时不烧 CPU, 也就不会在 g++ 编译这类 CPU 饱和场景下跟别的任务抢
   时间片, 进而让 RX 环溢出丢包。

   这条路目前走不通, 已退回协作式让出(见 net_poll_task)。
   原因在内核的异常返回路径, 不在网络层：

     boot/riscv64/exception.S 在 sched_check_and_yield_from_trap() 返回后,
     仍然假定 sp 指向进入 trap 时构造的那个帧：

         call sched_check_and_yield_from_trap   ← 这里可能已经切换了任务
         ld   t0, 32*8(sp) / csrw sepc, t0
         ld   t0, 35*8(sp) / csrw sstatus, t0   ← 仍按旧假设从栈上读

     被中断抢占的任务满足这个假设(它的 sp 本就是自己 trap frame 的基址),
     所以一直没暴露。但在任务上下文里通过 task_block() 睡下的任务不满足 ——
     它的 sp 指向内核栈中间的 sched_schedule 调用帧, 那里没有 trap frame。
     被唤醒切过去时会从栈上读到垃圾并写进 sstatus, 结果中断从此不再投递。

   实测(SG2002, LOG=none)：改成阻塞之后, tick 回调打在 10/20/30/40ms 后
   再无输出(定时器停摆), 串口失去响应, ping 不通；而 net-poll 的循环计数
   停在它阻塞的那一刻 —— 任务被解阻塞了, 但再没被调度起来。把阻塞改回
   task_yield() 后全部恢复：收包 95 Mbps, 零丢包。

   要支持这个模式, 得先让异常返回路径在调度切换之后重新取得当前任务的帧指针
   (例如把 frame 指针存进 per-CPU 变量, 由调度器在切换时更新)。
   在那之前, netdev 层的 netdev_rx_wakeup()(驱动 ISR 调用)只置标志, 不唤醒
   任何任务：net-poll 靠 netdev_rx_pending() 读这个标志来省掉空轮询。
*/

/*
   net_poll_wakeup - 收包中断/驱动 ISR 唤醒 net-poll

   只置事件位并唤醒等待者；rt_event_set() 是 ISR 安全的。net_init() 之前
   （WiFi probe 阶段）IRQ 可能已经注册，g_net_ready 保证不会碰未初始化的事件。
*/
void net_poll_wakeup(void)
{
    if (g_net_ready)
        rt_event_set(&g_net_wake, 1U);
}

uint64_t net_poll_iters(void)
{
    return g_poll_iters;
}

uint64_t net_poll_busy_ns(void)
{
    return g_poll_busy_ns;
}

void net_poll_task(void *arg)
{
    (void)arg;

    if (!g_net_ready) {
        KLOG_WARN("[net] poll task started before net_init\n");
        task_exit();
    }

    KLOG_NET("[net] poll task started\n");

    for (;;) {
        /*
           事件驱动 + 10ms 兜底：有收包中断立即醒，没中断时仍按 tick 处理
           lwIP 超时、DHCP 重传等。rt_event_wait() 到期靠 tick 的
           sleep_expire_ns 机制，超时返回 0。
        */
        rt_event_wait(&g_net_wake, 1U, false, 50ULL * 1000ULL * 1000ULL, true);
        uint64_t t0 = timer_get_ns();
        net_poll_once();
        g_poll_busy_ns += timer_get_ns() - t0;
        g_poll_iters++;
    }
}
