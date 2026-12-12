/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   kernel/linux/net/ifioctl.c — 传统 AF_INET socket ioctl 的 ifreq 接口

   为什么需要它：busybox 的 `ip` 走 rtnetlink（已经实现），但 `ifconfig`
   走的是 1990 年代那套 socket ioctl：
     socket(AF_INET, SOCK_DGRAM)
       → SIOCGIFCONF  枚举网卡
       → 对每张卡 SIOCGIFFLAGS / SIOCGIFADDR / SIOCGIFNETMASK /
         SIOCGIFBRDADDR / SIOCGIFHWADDR / SIOCGIFMTU / ...
   内核原先只实现了 SIOCGIFTXQLEN（为了 `ip link` 不刷屏），其它一律
   ENOSYS —— 所以 ifconfig 一上来就死在 SIOCGIFCONF。

   数据源统一走 net_get_loop_info / net_get_info / net_get_wifi_info，
   与 rtnetlink 完全同源（`ip addr` 和 `ifconfig` 不会给出两套说法）。

   只实现**查询（G）**方向；配置（S）方向返回 ENOSYS —— ifconfig 的配置
   模式会明确报错，不会假装成功。要改地址请用 `ip addr add` / `ip route`
   那套（rtnetlink）。

   struct ifreq 是 Linux uapi ABI：16 字节名字 + 24 字节 union，共 40 字节，
   三个 64 位架构一致（union 里最大的是 struct ifmap = 24 字节）。
*/

#include "linux/syscall_internal.h"
#include "net/net.h"
#include "string.h"

#ifndef AF_INET
#define AF_INET 2
#endif

#define IFNAMSIZ           16
#define IFREQ_SIZE         40 /* ifr_name[16] + union(24) */
#define IFREQ_SOCKADDR_OFF 0

#define SIOCGIFCONF    0x8912
#define SIOCGIFFLAGS   0x8913
#define SIOCSIFFLAGS   0x8914
#define SIOCGIFADDR    0x8915
#define SIOCSIFADDR    0x8916
#define SIOCGIFDSTADDR 0x8917
#define SIOCSIFDSTADDR 0x8918
#define SIOCGIFBRDADDR 0x8919
#define SIOCSIFBRDADDR 0x891a
#define SIOCGIFNETMASK 0x891b
#define SIOCSIFNETMASK 0x891c
#define SIOCGIFMETRIC  0x891d
#define SIOCGIFMTU     0x8921
#define SIOCSIFMTU     0x8922
#define SIOCSIFHWADDR  0x8924
#define SIOCGIFHWADDR  0x8927
#define SIOCGIFINDEX   0x8933
#define SIOCGIFTXQLEN  0x8942

/* linux/if.h 的 IFF_* 位（内核内部没有引入 uapi 头，按 ABI 值写死） */
#define IFF_UP        0x0001
#define IFF_BROADCAST 0x0002
#define IFF_LOOPBACK  0x0008
#define IFF_RUNNING   0x0040
#define IFF_MULTICAST 0x1000

#define ARPHRD_ETHER    1
#define ARPHRD_LOOPBACK 772

typedef struct {
    char name[IFNAMSIZ];
    uint8_t data[IFREQ_SIZE - IFNAMSIZ];
} ifreq_t;

typedef struct {
    int32_t len;
    void *buf;
} ifconf_t;

/* 与 rtnetlink 相同的三张网卡：lo、有线 av0、Wi-Fi wl0（后两者可能没起）。 */
static int collect(net_info_t *out, int max)
{
    net_info_t tmp;
    int n = 0;

    if (n < max && net_get_loop_info(&tmp) == 0)
        out[n++] = tmp;
    if (n < max && net_get_info(&tmp) == 0)
        out[n++] = tmp;
    if (n < max && net_get_wifi_info(&tmp) == 0)
        out[n++] = tmp;
    return n;
}

static int find_if(const char *name, net_info_t *out)
{
    net_info_t all[3];
    int n = collect(all, 3);

    for (int i = 0; i < n; i++) {
        if (strncmp(all[i].name, name, IFNAMSIZ) == 0) {
            *out = all[i];
            return 0;
        }
    }
    return -ENODEV;
}

/*
   在 union 里填一个 struct sockaddr（16 字节）：
   sa_family(2) + 端口/零 + 地址。ip/netmask 已经是网络字节序，
   直接按 4 字节 memcpy 就是正确的内存布局。
*/
static void put_sockaddr(uint8_t *data, uint16_t family, uint32_t addr_be, const uint8_t *mac)
{
    memset(data, 0, 16);
    data[0] = (uint8_t)(family & 0xffU);
    data[1] = (uint8_t)(family >> 8);
    if (mac) {
        memcpy(data + 2, mac, 6);
    } else {
        memcpy(data + 4, &addr_be, 4);
    }
}

static void put_i32(uint8_t *data, int32_t v)
{
    memcpy(data, &v, 4);
}

static uint16_t if_flags(const net_info_t *info)
{
    uint16_t f = 0;

    if (info->up)
        f |= IFF_UP;
    if (info->loop) {
        f |= IFF_LOOPBACK;
    } else {
        f |= IFF_BROADCAST | IFF_MULTICAST;
    }
    if (info->loop || info->link_up)
        f |= IFF_RUNNING;
    return f;
}

int net_ifioctl(uint32_t cmd, void *uarg)
{
    /* 只接 ifreq 家族的号。别的 socket ioctl（FIONBIO/FIONREAD/...）原样
       返回 ENOSYS，由 ioctl_handler 落 ENOTTY —— 不能拿它们的参数当 ifreq
       解释（长度和语义都不同）。 */
    switch (cmd) {
    case SIOCGIFCONF:
    case SIOCGIFFLAGS:
    case SIOCGIFADDR:
    case SIOCGIFDSTADDR:
    case SIOCGIFBRDADDR:
    case SIOCGIFNETMASK:
    case SIOCGIFMETRIC:
    case SIOCGIFMTU:
    case SIOCGIFHWADDR:
    case SIOCGIFINDEX:
    case SIOCGIFTXQLEN:
        /* 配置（S）方向：认这些号，但不实现 —— 给 EOPNOTSUPP，让 ifconfig
           报 "Operation not supported" 而不是 ioctl_handler 兜底的
           "Not a tty"（那是 ENOSYS 的统一映射，对网络 ioctl 太误导）。 */
    case SIOCSIFFLAGS:
    case SIOCSIFADDR:
    case SIOCSIFDSTADDR:
    case SIOCSIFBRDADDR:
    case SIOCSIFNETMASK:
    case SIOCSIFMTU:
    case SIOCSIFHWADDR:
        break;
    default:
        return -ENOSYS;
    }

    if (!uarg)
        return -EFAULT;

    if (cmd == SIOCGIFCONF) {
        ifconf_t ifc;
        net_info_t all[3];
        int n;
        int written = 0;

        if (copy_from_user_bytes(uarg, &ifc, sizeof(ifc)) < 0)
            return -EFAULT;
        if (ifc.len < 0)
            return -EINVAL;

        n = collect(all, 3);
        for (int i = 0; i < n; i++) {
            ifreq_t r;

            if (written + IFREQ_SIZE > (int)ifc.len)
                break;
            memset(&r, 0, sizeof(r));
            strncpy(r.name, all[i].name, IFNAMSIZ);
            put_sockaddr(r.data + IFREQ_SOCKADDR_OFF, AF_INET, all[i].ip, NULL);
            if (copy_to_user_bytes(&r, (uint8_t *)ifc.buf + written, IFREQ_SIZE) < 0)
                return -EFAULT;
            written += IFREQ_SIZE;
        }

        ifc.len = written;
        if (copy_to_user_bytes(&ifc.len, uarg, sizeof(ifc.len)) < 0)
            return -EFAULT;
        return 0;
    }

    ifreq_t r;
    net_info_t info;

    if (copy_from_user_bytes(uarg, &r, sizeof(r)) < 0)
        return -EFAULT;
    if (find_if(r.name, &info) < 0)
        return -ENODEV;

    switch (cmd) {
    case SIOCGIFFLAGS: {
        uint16_t f = if_flags(&info);
        memcpy(r.data, &f, sizeof(f));
        break;
    }
    case SIOCGIFADDR:
    case SIOCGIFDSTADDR:
        put_sockaddr(r.data, AF_INET, info.ip, NULL);
        break;
    case SIOCGIFBRDADDR:
        /* 广播地址 = ip | ~netmask；lo 没有广播，给 0.0.0.0。 */
        put_sockaddr(r.data, AF_INET, info.loop ? 0U : (info.ip | ~info.netmask), NULL);
        break;
    case SIOCGIFNETMASK:
        put_sockaddr(r.data, AF_INET, info.netmask, NULL);
        break;
    case SIOCGIFHWADDR:
        put_sockaddr(r.data, info.loop ? ARPHRD_LOOPBACK : ARPHRD_ETHER, 0, info.mac);
        break;
    case SIOCGIFMETRIC:
        put_i32(r.data, 0);
        break;
    case SIOCGIFMTU:
        put_i32(r.data, (int32_t)(info.mtu ? info.mtu : (info.loop ? 65536U : 1500U)));
        break;
    case SIOCGIFINDEX:
        put_i32(r.data, (int32_t)info.index);
        break;
    case SIOCGIFTXQLEN:
        put_i32(r.data, 1000);
        break;
    default:
        /* 配置方向只有 rtnetlink 的写路径（且目前也只支持默认路由） */
        return -ENOTSUP;
    }

    if (copy_to_user_bytes(&r, uarg, sizeof(r)) < 0)
        return -EFAULT;
    return 0;
}
