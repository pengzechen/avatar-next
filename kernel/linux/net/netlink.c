/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   kernel/linux/net/netlink.c — rtnetlink（AF_NETLINK / NETLINK_ROUTE）

   目标：让 busybox 的 `ip addr` / `ip link` / `ip route` 能直接工作，而不是
   自己维护一个私有的 ip 命令。dump 请求：

       RTM_GETLINK   → RTM_NEWLINK   (ifinfomsg + IFLA_*)  lo / av0 / wl0
       RTM_GETADDR   → RTM_NEWADDR   (ifaddrmsg + IFA_*)   lo / av0 / wl0
       RTM_GETROUTE  → RTM_NEWROUTE  (rtmsg + RTA_*)       默认 + 两条直连

   配置类请求只支持 **default route**（RTM_NEWROUTE / RTM_DELROUTE）：
   用来在 av0 / wl0 之间切默认网卡。busybox `ip` 的 `dev wl0` 依赖
   SIOCGIFINDEX（内核还没实现），所以按 RTA_GATEWAY 所在子网推断网卡：

       ip route replace default via 192.168.1.1     # -> wl0
       ip route replace default via 192.168.100.1   # -> av0

   RTM_NEWADDR/DELADDR、RTM_NEWLINK set、其它路由、netlink 组播/事件
   都不实现。地址来源是 net_get_info()（av0）、net_get_wifi_info()（wl0）
   和 net_get_loop_info()（lo）。

   响应一次生成到 netlink_sock_t.buf，带 NLM_F_MULTI，最后一条是
   NLMSG_DONE —— 这正是 busybox libnetlink 的 rtnl_dump_filter() 期望的形状。
*/

#include "linux/netlink.h"
#include "linux/net/netlink.h"
#include "net/net.h"
#include "mm/kmalloc.h"
#include "string.h"

#ifndef AF_INET
#define AF_INET 2
#endif

#define NL_BUF_SIZE 4096U

/* lwIP 里的 IPv4 地址/掩码是网络字节序；netlink 属性也用网络字节序，
   但算 prefix / network / broadcast 时要主机序。三个目标架构都是小端。 */
static uint32_t nl_bswap32(uint32_t v)
{
    /* 不用 __builtin_bswap32：RISC-V 会生成对 libgcc 的 __bswapsi2 调用，
       而我们 freestanding 链接没有 libgcc。 */
    return ((v & 0x000000ffU) << 24) | ((v & 0x0000ff00U) << 8) | ((v & 0x00ff0000U) >> 8) |
           ((v & 0xff000000U) >> 24);
}

static int mask_prefix(uint32_t netmask_be)
{
    uint32_t m = nl_bswap32(netmask_be);
    int p = 0;
    while (m & 0x80000000U) {
        p++;
        m <<= 1;
    }
    return p;
}

struct nl_builder {
    uint8_t *buf;
    uint32_t cap;
    uint32_t off;
    uint32_t seq;
};

static struct nlmsghdr *b_msg(struct nl_builder *b, uint16_t type, uint16_t flags, uint32_t payload)
{
    b->off = NLMSG_ALIGN(b->off);
    uint32_t total = NLMSG_LENGTH(payload);
    if (b->off + total > b->cap)
        return NULL;

    struct nlmsghdr *h = (struct nlmsghdr *)(b->buf + b->off);
    memset(h, 0, sizeof(*h));
    h->nlmsg_len = total;
    h->nlmsg_type = type;
    h->nlmsg_flags = flags;
    h->nlmsg_seq = b->seq;
    h->nlmsg_pid = 0;
    b->off += total;
    return h;
}

static bool b_attr(struct nl_builder *b, struct nlmsghdr *h, uint16_t type, const void *data, uint32_t len)
{
    b->off = NLMSG_ALIGN(b->off);
    uint32_t alen = RTA_LENGTH(len);
    if (b->off + alen > b->cap)
        return false;

    struct rtattr *a = (struct rtattr *)(b->buf + b->off);
    a->rta_len = (uint16_t)alen;
    a->rta_type = type;
    if (len && data)
        memcpy(RTA_DATA(a), data, len);
    uint32_t used = RTA_ALIGN(sizeof(struct rtattr)) + len;
    if (alen > used)
        memset((uint8_t *)a + used, 0, alen - used);

    b->off += alen;
    uint32_t msg_off = (uint32_t)((uint8_t *)h - b->buf);
    h->nlmsg_len = NLMSG_ALIGN(b->off - msg_off);
    return true;
}

static bool build_link(struct nl_builder *b, const net_info_t *ni)
{
    struct nlmsghdr *h = b_msg(b, RTM_NEWLINK, NLM_F_MULTI, sizeof(struct ifinfomsg));
    if (!h)
        return false;

    struct ifinfomsg *ifi = (struct ifinfomsg *)NLMSG_DATA(h);
    memset(ifi, 0, sizeof(*ifi));
    ifi->ifi_family = 0; /* AF_UNSPEC */
    ifi->ifi_type = ni->loop ? ARPHRD_LOOPBACK : ARPHRD_ETHER;
    ifi->ifi_index = (int32_t)ni->index;
    ifi->ifi_flags = ni->loop ? (IFF_LOOPBACK | IFF_UP | IFF_RUNNING) : (IFF_BROADCAST | IFF_MULTICAST);
    if (!ni->loop && ni->up)
        ifi->ifi_flags |= IFF_UP | IFF_RUNNING;
    if (!ni->loop && ni->link_up)
        ifi->ifi_flags |= IFF_LOWER_UP;
    ifi->ifi_change = 0;

    uint8_t operstate = ni->link_up ? 6 : 2; /* IF_OPER_UP / IF_OPER_DOWN */
    uint32_t mtu = ni->mtu;

    if (!b_attr(b, h, IFLA_IFNAME, ni->name, (uint32_t)strlen(ni->name) + 1))
        return false;
    if (!ni->loop && !b_attr(b, h, IFLA_ADDRESS, ni->mac, sizeof(ni->mac)))
        return false;
    if (!b_attr(b, h, IFLA_MTU, &mtu, sizeof(mtu)))
        return false;
    if (!b_attr(b, h, IFLA_OPERSTATE, &operstate, sizeof(operstate)))
        return false;
    return true;
}

static bool build_addr(struct nl_builder *b, const net_info_t *ni)
{
    struct nlmsghdr *h = b_msg(b, RTM_NEWADDR, NLM_F_MULTI, sizeof(struct ifaddrmsg));
    if (!h)
        return false;

    struct ifaddrmsg *ifa = (struct ifaddrmsg *)NLMSG_DATA(h);
    memset(ifa, 0, sizeof(*ifa));
    ifa->ifa_family = AF_INET;
    ifa->ifa_prefixlen = (uint8_t)mask_prefix(ni->netmask);
    ifa->ifa_flags = IFA_F_PERMANENT;
    ifa->ifa_scope = ni->loop ? RT_SCOPE_HOST : RT_SCOPE_UNIVERSE;
    ifa->ifa_index = ni->index;

    uint32_t ip = ni->ip;
    uint32_t mask = ni->netmask;
    uint32_t bcast = nl_bswap32(nl_bswap32(ip) | ~nl_bswap32(mask));

    if (!b_attr(b, h, IFA_LOCAL, &ip, sizeof(ip)))
        return false;
    if (!b_attr(b, h, IFA_ADDRESS, &ip, sizeof(ip)))
        return false;
    /* 回环地址没有广播地址，Linux 也不给 lo 导出 IFA_BROADCAST。 */
    if (!ni->loop && !b_attr(b, h, IFA_BROADCAST, &bcast, sizeof(bcast)))
        return false;
    if (!b_attr(b, h, IFA_LABEL, ni->name, (uint32_t)strlen(ni->name) + 1))
        return false;

    struct ifa_cacheinfo ci;
    memset(&ci, 0, sizeof(ci));
    ci.ifa_prefered = 0xffffffffU;
    ci.ifa_valid = 0xffffffffU;
    if (!b_attr(b, h, IFA_CACHEINFO, &ci, sizeof(ci)))
        return false;
    return true;
}

static bool build_default_route(struct nl_builder *b, const net_info_t *ni)
{
    uint32_t gw_be = ni->gw;
    uint32_t ip_be = ni->ip;
    uint32_t oif = ni->index;

    if (gw_be == 0)
        return true;

    struct nlmsghdr *h = b_msg(b, RTM_NEWROUTE, NLM_F_MULTI, sizeof(struct rtmsg));
    if (!h)
        return false;
    struct rtmsg *rtm = (struct rtmsg *)NLMSG_DATA(h);
    memset(rtm, 0, sizeof(*rtm));
    rtm->rtm_family = AF_INET;
    rtm->rtm_dst_len = 0;
    rtm->rtm_table = RT_TABLE_MAIN;
    rtm->rtm_protocol = RTPROT_BOOT;
    rtm->rtm_scope = RT_SCOPE_UNIVERSE;
    rtm->rtm_type = RTN_UNICAST;
    if (!b_attr(b, h, RTA_GATEWAY, &gw_be, sizeof(gw_be)))
        return false;
    if (!b_attr(b, h, RTA_OIF, &oif, sizeof(oif)))
        return false;
    if (!b_attr(b, h, RTA_PREFSRC, &ip_be, sizeof(ip_be)))
        return false;
    return true;
}

static bool build_prefix_route(struct nl_builder *b, const net_info_t *ni)
{
    int prefix = mask_prefix(ni->netmask);
    uint32_t ip_be = ni->ip;
    uint32_t mask_be = ni->netmask;
    uint32_t net_be = nl_bswap32(nl_bswap32(ip_be) & nl_bswap32(mask_be));
    uint32_t oif = ni->index;

    if (ip_be == 0)
        return true;

    struct nlmsghdr *h = b_msg(b, RTM_NEWROUTE, NLM_F_MULTI, sizeof(struct rtmsg));
    if (!h)
        return false;
    struct rtmsg *rtm = (struct rtmsg *)NLMSG_DATA(h);
    memset(rtm, 0, sizeof(*rtm));
    rtm->rtm_family = AF_INET;
    rtm->rtm_dst_len = (uint8_t)prefix;
    rtm->rtm_table = RT_TABLE_MAIN;
    rtm->rtm_protocol = RTPROT_KERNEL;
    rtm->rtm_scope = RT_SCOPE_LINK;
    rtm->rtm_type = RTN_UNICAST;
    if (!b_attr(b, h, RTA_DST, &net_be, sizeof(net_be)))
        return false;
    if (!b_attr(b, h, RTA_OIF, &oif, sizeof(oif)))
        return false;
    if (!b_attr(b, h, RTA_PREFSRC, &ip_be, sizeof(ip_be)))
        return false;
    return true;
}

static bool build_loop_route(struct nl_builder *b, const net_info_t *lo)
{
    /* 127.0.0.0/8 dev lo scope host。Linux 把这条放在 local 表，但 busybox
       `ip route` 只看 main 表；我们只有一张合成表，直接导出更直观。 */
    uint32_t net_be = nl_bswap32(nl_bswap32(lo->ip) & nl_bswap32(lo->netmask));
    uint32_t oif = lo->index;

    struct nlmsghdr *h = b_msg(b, RTM_NEWROUTE, NLM_F_MULTI, sizeof(struct rtmsg));
    if (!h)
        return false;

    struct rtmsg *rtm = (struct rtmsg *)NLMSG_DATA(h);
    memset(rtm, 0, sizeof(*rtm));
    rtm->rtm_family = AF_INET;
    rtm->rtm_dst_len = (uint8_t)mask_prefix(lo->netmask);
    rtm->rtm_table = RT_TABLE_MAIN;
    rtm->rtm_protocol = RTPROT_KERNEL;
    rtm->rtm_scope = RT_SCOPE_HOST;
    rtm->rtm_type = RTN_UNICAST;
    if (!b_attr(b, h, RTA_DST, &net_be, sizeof(net_be)))
        return false;
    if (!b_attr(b, h, RTA_OIF, &oif, sizeof(oif)))
        return false;
    return true;
}

static void nl_free_buf(netlink_sock_t *nl)
{
    if (nl->buf)
        kfree(nl->buf);
    nl->buf = NULL;
    nl->len = 0;
    nl->pos = 0;
}

static int nl_reply_ack(netlink_sock_t *nl, const struct nlmsghdr *req, int error)
{
    nl_free_buf(nl);
    nl->buf = (uint8_t *)kmalloc(NL_BUF_SIZE);
    if (!nl->buf)
        return -105;

    struct nl_builder b = { .buf = nl->buf, .cap = NL_BUF_SIZE, .off = 0, .seq = req->nlmsg_seq };
    struct nlmsghdr *h = b_msg(&b, NLMSG_ERROR, 0, sizeof(struct nlmsgerr));
    if (!h) {
        nl_free_buf(nl);
        return -105;
    }

    struct nlmsgerr *e = (struct nlmsgerr *)NLMSG_DATA(h);
    memset(e, 0, sizeof(*e));
    e->error = error;
    memcpy(&e->msg, req, sizeof(*req));
    nl->len = b.off;
    nl->pos = 0;
    return 0;
}

static bool nl_addr_in_subnet(uint32_t addr_be, uint32_t ip_be, uint32_t mask_be)
{
    return (addr_be & mask_be) == (ip_be & mask_be);
}

/*
   配置类请求只支持 default route，用来在 av0 / wl0 之间切换默认网卡：
     ip route replace default via 192.168.1.1 dev wl0
     ip route replace default via 192.168.100.1 dev av0
   RTA_GATEWAY 不解析：网关用 netif 上已有的（DHCP/静态配置）。
*/
static int nl_handle_route_update(netlink_sock_t *nl, const struct nlmsghdr *nh)
{
    const struct rtmsg *rtm;
    const uint8_t *p, *end;
    uint32_t oif = 0;
    uint32_t gw_be = 0;

    if (!nh || nh->nlmsg_len < NLMSG_LENGTH(sizeof(struct rtmsg)))
        return nl_reply_ack(nl, nh, -22);

    rtm = (const struct rtmsg *)NLMSG_DATA(nh);
    if (rtm->rtm_family != AF_INET || rtm->rtm_dst_len != 0)
        return nl_reply_ack(nl, nh, -95);

    if (nh->nlmsg_type == RTM_DELROUTE) {
        net_info_t av0;
        if (net_get_info(&av0) != 0)
            return nl_reply_ack(nl, nh, -19);
        return nl_reply_ack(nl, nh, net_set_default_by_index(av0.index) == 0 ? 0 : -19);
    }

    p = (const uint8_t *)rtm + NLMSG_ALIGN(sizeof(*rtm));
    end = (const uint8_t *)nh + nh->nlmsg_len;
    while (p + sizeof(struct rtattr) <= end) {
        const struct rtattr *a = (const struct rtattr *)p;
        if (a->rta_len < sizeof(*a) || p + a->rta_len > end)
            break;
        if (a->rta_type == RTA_OIF && RTA_PAYLOAD(a) >= 4)
            memcpy(&oif, RTA_DATA(a), sizeof(oif));
        else if (a->rta_type == RTA_GATEWAY && RTA_PAYLOAD(a) >= 4)
            memcpy(&gw_be, RTA_DATA(a), sizeof(gw_be));
        p += RTA_ALIGN(a->rta_len);
    }

    /*
       busybox `ip` 用 if_nametoindex() 解析 "dev wl0"，而本内核还没有
       SIOCGIFINDEX，所以它只能走 `ip route replace default via X`。
       这里按网关所在子网自动选 av0 / wl0。
    */
    if (oif == 0 && gw_be != 0) {
        net_info_t av0, wl;

        if (net_get_info(&av0) == 0 &&
            nl_addr_in_subnet(gw_be, av0.ip, av0.netmask))
            oif = av0.index;
        else if (net_get_wifi_info(&wl) == 0 &&
                 nl_addr_in_subnet(gw_be, wl.ip, wl.netmask))
            oif = wl.index;
    }

    if (oif == 0)
        return nl_reply_ack(nl, nh, -22);
    return nl_reply_ack(nl, nh, net_set_default_by_index((int)oif) == 0 ? 0 : -19);
}

int netlink_bind(netlink_sock_t *nl, uint32_t pid)
{
    if (!nl)
        return -22;
    nl->pid = pid;
    return 0;
}

int netlink_send(netlink_sock_t *nl, const void *buf, size_t len)
{
    if (!nl || !buf || len < sizeof(struct nlmsghdr))
        return -22;

    struct nlmsghdr req;
    memcpy(&req, buf, sizeof(req));
    if (req.nlmsg_len < sizeof(req) || req.nlmsg_len > len)
        return -22;

    if (req.nlmsg_type == RTM_NEWROUTE || req.nlmsg_type == RTM_DELROUTE) {
        int rc = nl_handle_route_update(nl, (const struct nlmsghdr *)buf);
        return rc == 0 ? (int)len : rc;
    }

    nl_free_buf(nl);
    nl->buf = (uint8_t *)kmalloc(NL_BUF_SIZE);
    if (!nl->buf)
        return -105;

    struct nl_builder b = { .buf = nl->buf, .cap = NL_BUF_SIZE, .off = 0, .seq = req.nlmsg_seq };
    net_info_t ni, lo, wl, def;
    bool has_lo = (net_get_loop_info(&lo) == 0);
    bool has_av0 = (net_get_info(&ni) == 0);
    bool has_wl = (net_get_wifi_info(&wl) == 0);
    bool has_def = (net_get_default_info(&def) == 0);
    bool ok = true;

    switch (req.nlmsg_type) {
    case RTM_GETLINK:
        /* 顺序：lo、av0、wl0。wl0 没加入/没 DHCP 地址时不显示。 */
        ok = has_av0 && (!has_lo || build_link(&b, &lo)) && build_link(&b, &ni) &&
             (!has_wl || build_link(&b, &wl));
        break;
    case RTM_GETADDR:
        ok = has_av0 && (!has_lo || build_addr(&b, &lo)) && build_addr(&b, &ni) &&
             (!has_wl || build_addr(&b, &wl));
        break;
    case RTM_GETROUTE:
        ok = (!has_def || build_default_route(&b, &def)) &&
             (!has_av0 || build_prefix_route(&b, &ni)) &&
             (!has_wl || build_prefix_route(&b, &wl));
        if (ok && has_lo)
            ok = build_loop_route(&b, &lo);
        break;
    case RTM_GETNEIGH:
        /* 没有 ARP 表导出；返回空 dump，`ip neigh` 显示为空而不是报错 */
        break;
    default: {
        struct nlmsghdr *h = b_msg(&b, NLMSG_ERROR, 0, sizeof(struct nlmsgerr));
        if (!h) {
            ok = false;
            break;
        }
        struct nlmsgerr *e = (struct nlmsgerr *)NLMSG_DATA(h);
        memset(e, 0, sizeof(*e));
        e->error = -95; /* EOPNOTSUPP */
        memcpy(&e->msg, &req, sizeof(req));
        break;
    }
    }

    if (ok) {
        struct nlmsghdr *done = b_msg(&b, NLMSG_DONE, NLM_F_MULTI, 0);
        if (!done)
            ok = false;
    }

    if (!ok) {
        nl_free_buf(nl);
        return -105;
    }

    nl->len = b.off;
    nl->pos = 0;
    return (int)len;
}

int netlink_recv(netlink_sock_t *nl, void *buf, size_t len)
{
    if (!nl || !buf)
        return -22;
    if (!nl->buf || nl->pos >= nl->len)
        return -11; /* EAGAIN：netlink dump 已经消费完 */

    uint32_t left = nl->len - nl->pos;
    uint32_t n = (uint32_t)((len < left) ? len : left);
    memcpy(buf, nl->buf + nl->pos, n);
    nl->pos += n;

    if (nl->pos >= nl->len)
        nl_free_buf(nl);

    return (int)n;
}

void netlink_close(netlink_sock_t *nl)
{
    if (!nl)
        return;
    nl_free_buf(nl);
    nl->pid = 0;
}

bool netlink_readable(const netlink_sock_t *nl)
{
    return nl && nl->buf && nl->pos < nl->len;
}

uint32_t netlink_pid(const netlink_sock_t *nl)
{
    return nl ? nl->pid : 0;
}
