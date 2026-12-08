/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   driver/wifi/wifi_log.h — 状态 dump 的输出累积器

   /proc/wifi 的每一行都是“往固定 buffer 末尾追加一段格式化文本”。原来
   每个 dump 函数都手写

       n += fmt(buf + n, cap - n, ...);

   有两个问题：

     1. n 一旦超过 cap，cap - n 就是负数，继续往下传；fmt 的实现必须
        自己防御（my_vsnprintf 在这种情况下什么也写不了，但调用方
        并不知道自己已经越界）；
     2. 每个文件各写一份 va_list 包装（rt_printf / wifi_printf），
        实际都只是转调 my_vsnprintf。

   这里用一个小累积器把“还能写多少”收口：len 永远在 [0, cap-1]，
   每次写之前检查剩余空间，写完统一补 NUL。dump 函数只需要顺序调用
   wifi_dump_printf()，最后 return wifi_dump_end()。

   只在 dump 路径（进程上下文、低频）使用，ISR 里不要用。
*/

#ifndef DRIVER_WIFI_WIFI_LOG_H
#define DRIVER_WIFI_WIFI_LOG_H

#include "types.h"
#include "arg.h"

/*
   这里是 lib/libc/vsnprintf.c 提供的 va_list 入口（本内核唯一的格式化
   实现）。wifi 内部只有 dump 需要它，所以声明就放在本头里，probe /
   rtl8852be / linux_compat 不必各写一份 extern。
*/
int my_vsnprintf(char *buf, int size, const char *fmt, va_list va);

struct wifi_dump {
    char *buf; /* 目标 buffer；cap == 0 时不再解引用 */
    int cap;   /* buffer 总容量（含结尾 NUL） */
    int len;   /* 已写入的字符数（不含 NUL） */
};

/* cap 是 size_t，内部按 int 记账；大于 INT_MAX 的 buffer 这里用不上。 */
static inline void wifi_dump_init(struct wifi_dump *d, char *buf, size_t cap)
{
    d->buf = buf;
    if (!buf || cap == 0) {
        d->cap = 0;
        d->len = 0;
        return;
    }

    d->cap = (cap > 0x7FFFFFFFUL) ? 0x7FFFFFFF : (int)cap;
    d->len = 0;
    d->buf[0] = '\0';
}

/*
   fmt 必须是字面量才能做格式检查（和 printf 一样的约束）。这里显式加
   format 属性：dump 的格式串很长，%u/%s 和实参类型错了编译期就能发现。
*/
static inline void wifi_dump_printf(struct wifi_dump *d, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));
static inline void wifi_dump_printf(struct wifi_dump *d, const char *fmt, ...)
{
    va_list ap;
    int room;
    int n;

    if (d->cap <= 0 || d->len >= d->cap - 1)
        return;

    room = d->cap - d->len;
    va_start(ap, fmt);
    n = my_vsnprintf(d->buf + d->len, room, fmt, ap);
    va_end(ap);

    /* my_vsnprintf 返回“本该写多长”，截断时只能前进 room-1。 */
    if (n <= 0)
        return;
    if (n > room - 1)
        n = room - 1;
    d->len += n;
}

/* 补 NUL 并返回真正可用的字节数（不含 NUL）。 */
static inline int wifi_dump_end(struct wifi_dump *d)
{
    if (d->cap > 0)
        d->buf[d->len] = '\0';
    return d->len;
}

#endif /* DRIVER_WIFI_WIFI_LOG_H */
